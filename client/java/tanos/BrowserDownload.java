package tanos;

import javax.swing.BorderFactory;
import javax.swing.Box;
import javax.swing.BoxLayout;
import javax.swing.ImageIcon;
import javax.swing.JButton;
import javax.swing.JComponent;
import javax.swing.JFrame;
import javax.swing.JLabel;
import javax.swing.JOptionPane;
import javax.swing.JPanel;
import javax.swing.JProgressBar;
import javax.swing.JTextField;
import javax.swing.SwingUtilities;
import javax.swing.Timer;
import javax.swing.WindowConstants;
import java.awt.BorderLayout;
import java.awt.Desktop;
import java.awt.FlowLayout;
import java.awt.GraphicsEnvironment;
import java.awt.Image;
import java.awt.event.WindowAdapter;
import java.awt.event.WindowEvent;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.SocketException;
import java.net.SocketTimeoutException;
import java.net.URI;
import java.net.URL;
import java.net.URLEncoder;
import java.net.UnknownHostException;
import java.nio.charset.StandardCharsets;
import java.nio.file.AccessDeniedException;
import java.nio.file.DirectoryStream;
import java.nio.file.FileSystemException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.nio.file.StandardCopyOption;
import java.nio.file.attribute.BasicFileAttributes;
import java.nio.file.attribute.PosixFilePermissions;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * Downloads the browser (darkbot_browser_linux.AppImage) of this Tanos API version from its
 * GitHub release (or from the URL given to build.sh --browser-url), in a window meant for every
 * user: it says in plain words what happens and what to do, shows the progress, and has buttons
 * to stop the download or to download the file with the web browser instead. In that case it
 * waits for the file in the user's Downloads folder and moves it into the bot's lib folder by
 * itself. A file must have the SHA256 the library was built with, otherwise it doesn't replace
 * anything.
 *
 * Built into DarkTanos.so: client/browser_download.cpp defines this class in the bot's JVM (in
 * a class loader of its own) when the browser file is missing or of another version, and
 * registers {@link #log} for the Tanos log. It must compile to this one class file: no inner
 * or anonymous classes (lambdas are fine), see cmake/embed_class.cmake.
 */
public final class BrowserDownload extends WindowAdapter {

    private static final String FILE_NAME = "darkbot_browser_linux.AppImage";
    // files a web browser saves: darkbot_browser_linux.AppImage, darkbot_browser_linux (1).AppImage, ...
    private static final String FILE_GLOB = "darkbot_browser_linux*.AppImage";
    private static final String NAME = "DarkBot Browser";
    // free space left over after the download
    private static final long SPARE_BYTES = 16L << 20;
    private static final int TEXT_WIDTH = 470;
    private static final int WATCH_INTERVAL_MS = 2000;

    /** Writes a line to the Tanos log (registered by browser_download.cpp). */
    private static native void log(String line);

    private final String url, pageUrl, sha256, version;
    private final Path target, part;
    private final boolean missing;
    private final boolean direct; // no download page: the web browser opens the file's URL
    private final boolean headless = GraphicsEnvironment.isHeadless();

    // Every download, every wait for the user's download and every stop takes a new
    // generation: a worker or a window update of an older one sees that it's out of date.
    private final AtomicInteger generation = new AtomicInteger();
    private volatile Thread worker;
    private volatile HttpURLConnection connection;

    // window, on the event dispatch thread only
    private JFrame frame;
    private JLabel heading, status;
    private JPanel body, buttons;
    private JProgressBar progress;
    private boolean downloading; // closing the window asks first
    private boolean signIn;      // GitHub's download limit: the web browser needs the user's GitHub account
    private boolean done;        // the browser file is there: the window closes by itself

    private BrowserDownload(String url, String pageUrl, String target, String sha256, String version, boolean missing) {
        this.url = url;
        this.direct = pageUrl.isEmpty();
        this.pageUrl = direct ? url : pageUrl;
        this.sha256 = sha256;
        this.version = version;
        this.target = Paths.get(target);
        this.part = Paths.get(target + ".part");
        this.missing = missing;
    }

    /**
     * Opens the window and starts the download (called by browser_download.cpp, any thread).
     *
     * @param pageUrl the page with the file for the web browser, empty: the web browser opens |url|
     * @param missing true: there is no browser file, false: it's of another version
     */
    public static BrowserDownload start(String url, String pageUrl, String target, String sha256,
                                        String version, boolean missing) {
        BrowserDownload download = new BrowserDownload(url, pageUrl, target, sha256, version, missing);
        if (download.headless) {
            log("no display for the download window, downloading without it");
            download.download();
        } else {
            SwingUtilities.invokeLater(() -> {
                download.createWindow();
                download.download();
            });
        }
        return download;
    }

    /** The browser file is the right one now (e.g. copied by the user): the window says so and closes. */
    public void fileReady() {
        if (headless) {
            stopDownload();
            return;
        }
        SwingUtilities.invokeLater(() -> {
            if (frame == null || !frame.isDisplayable() || done)
                return;
            stopDownload();
            log("the browser file is in the lib folder now");
            showDone("The " + NAME + " is in the bot's lib folder now.");
        });
    }

    @Override
    public void windowClosing(WindowEvent e) {
        if (done) {
            frame.dispose();
            return;
        }
        if (downloading) {
            Object[] options = {"Stop the download", "Continue the download"};
            int choice = JOptionPane.showOptionDialog(frame,
                    "Stop the download?\nThe bot can't play without the " + NAME + ".",
                    "Stop the download?", JOptionPane.YES_NO_OPTION, JOptionPane.WARNING_MESSAGE,
                    null, options, options[1]);
            if (choice != 0)
                return;
        }
        close();
    }

    // --- download (worker thread) ---

    private void download() {
        int gen = generation.incrementAndGet();
        Thread previous = worker;
        Thread thread = new Thread(() -> run(gen, previous), "Tanos browser download");
        thread.setDaemon(true);
        worker = thread;
        if (!headless)
            showDownloading();
        thread.start();
    }

    private void stopDownload() {
        generation.incrementAndGet();
        HttpURLConnection c = connection;
        if (c != null)
            c.disconnect(); // ends a read that waits for data
    }

    private boolean current(int gen) {
        return gen == generation.get();
    }

    // A worker deletes the part file on the way out: the next one waits for it.
    private static boolean join(Thread previous) {
        if (previous == null)
            return true;
        try {
            previous.join();
            return true;
        } catch (InterruptedException e) {
            return false;
        }
    }

    private void run(int gen, Thread previous) {
        if (!join(previous) || !current(gen))
            return;

        HttpURLConnection c = null;
        long started = System.nanoTime();
        try {
            log("downloading " + url + " to " + target);
            Files.createDirectories(target.getParent());
            Files.deleteIfExists(part);

            c = (HttpURLConnection) new URL(url).openConnection();
            connection = c;
            if (!current(gen))
                return;
            c.setConnectTimeout(30_000);
            c.setReadTimeout(60_000);
            c.setRequestProperty("User-Agent", "DarkTanos/" + version);

            int code = c.getResponseCode();
            if (githubLimit(code)) {
                String retryAfter = c.getHeaderField("Retry-After");
                log("HTTP " + code + " " + c.getResponseMessage() + " for " + url + ", Retry-After " + retryAfter
                        + ": GitHub's limit for downloads without an account. Sign in to GitHub in a web browser,"
                        + " download " + pageUrl + " and put " + FILE_NAME + " into " + target.getParent());
                ui(gen, () -> showGithubLimit(retryAfter));
                return;
            }
            if (code != HttpURLConnection.HTTP_OK) {
                log("HTTP " + code + " " + c.getResponseMessage() + " for " + url
                        + (code == HttpURLConnection.HTTP_NOT_FOUND && !direct
                        ? " (a DarkTanos.so newer than the latest release needs the browser of its own build)" : ""));
                throw new IOException(code == HttpURLConnection.HTTP_NOT_FOUND
                        ? "The " + (direct ? "download server" : "download page") + " has no " + NAME
                        + " for this version (" + version + ")."
                        : "The download server answered with an error (HTTP " + code + ").");
            }

            long total = c.getContentLengthLong();
            long free = Files.getFileStore(target.getParent()).getUsableSpace();
            if (total > 0 && free < total + SPARE_BYTES)
                throw new IOException(String.format("There is not enough free disk space: %.0f MB are needed,"
                        + " only %.0f MB are free.", mb(total + SPARE_BYTES), mb(free)));

            MessageDigest digest = MessageDigest.getInstance("SHA-256");
            long received = 0, lastUpdate = 0;
            int loggedQuarters = 0;
            try (InputStream in = c.getInputStream(); OutputStream out = Files.newOutputStream(part)) {
                byte[] buffer = new byte[1 << 16];
                for (int n; (n = in.read(buffer)) != -1; ) {
                    if (!current(gen))
                        return;
                    out.write(buffer, 0, n);
                    digest.update(buffer, 0, n);
                    received += n;

                    long now = System.nanoTime();
                    if (now - lastUpdate > 200_000_000L) {
                        lastUpdate = now;
                        long r = received, elapsed = now - started;
                        ui(gen, () -> showProgress(r, total, elapsed));
                    }
                    if (total > 0 && received * 4 / total > loggedQuarters && received < total) {
                        loggedQuarters = (int) (received * 4 / total);
                        log(String.format("%d%% (%.1f of %.1f MB)", loggedQuarters * 25, mb(received), mb(total)));
                    }
                }
            }
            if (!current(gen))
                return;
            if (total > 0 && received != total) {
                log(String.format("the connection ended after %d of %d bytes", received, total));
                throw new IOException("The connection broke off during the download.");
            }

            String hash = hex(digest.digest());
            if (!hash.equalsIgnoreCase(sha256)) {
                log("SHA256 of the download " + hash + " is not the expected " + sha256 + " (a DarkTanos.so you"
                        + " built yourself needs the browser of the same build: browser/dist/" + FILE_NAME + ")");
                throw new IOException("The downloaded file doesn't belong to this version of the bot's"
                        + " DarkTanos.so (" + version + "). Get DarkTanos.so and the " + NAME
                        + " from the same " + (direct ? "place." : "download page."));
            }

            if (!current(gen))
                return;
            install(part);
            log(String.format("downloaded and verified %s (%.1f MB in %d s)", target, mb(received),
                    (System.nanoTime() - started) / 1_000_000_000L));
            ui(gen, () -> showDone("The " + NAME + " was downloaded."));
        } catch (Exception e) {
            if (current(gen)) { // otherwise stopped: the disconnect ends the read with an exception
                log("download failed: " + e);
                String text = describe(e);
                ui(gen, () -> showFailed(text));
            }
        } finally {
            if (connection == c)
                connection = null;
            if (c != null)
                c.disconnect();
            deletePart();
        }
    }

    /** A complete browser file of this build becomes the bot's browser. */
    private void install(Path file) throws IOException {
        Files.setPosixFilePermissions(file, PosixFilePermissions.fromString("rwxr-xr-x"));
        Files.move(file, target, StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.ATOMIC_MOVE);
    }

    private void deletePart() {
        try {
            Files.deleteIfExists(part);
        } catch (IOException ignored) {
        }
    }

    /** What went wrong, in words for every user (the log has the details). */
    private String describe(Exception e) {
        if (e instanceof UnknownHostException || e instanceof SocketTimeoutException || e instanceof SocketException)
            return "There is no connection to the download server (" + host() + ")."
                    + " Please check your internet connection.";
        if (e instanceof AccessDeniedException)
            return "The bot is not allowed to save files in its lib folder: " + target.getParent();
        if (e instanceof FileSystemException)
            return "The file can't be saved in the bot's lib folder: " + target.getParent();
        if (e instanceof IOException && e.getMessage() != null)
            return e.getMessage();
        return "Unexpected error: " + e;
    }

    /**
     * GitHub limits requests without an account per internet address and answers with 429 or 403
     * then (a release that doesn't exist is a 404). A signed-in web browser has a higher limit.
     */
    private boolean githubLimit(int code) {
        return (code == 429 || code == HttpURLConnection.HTTP_FORBIDDEN) && host().equalsIgnoreCase("github.com");
    }

    private String host() {
        try {
            return new URL(url).getHost();
        } catch (IOException e) {
            return url;
        }
    }

    // --- download with the web browser: wait for the file in the Downloads folder ---

    private void startWatching() {
        int gen = generation.incrementAndGet();
        Thread previous = worker;
        Thread thread = new Thread(() -> watch(gen, previous), "Tanos browser file watch");
        thread.setDaemon(true);
        worker = thread;
        thread.start();
    }

    /**
     * Looks for the file the user downloads with the web browser in the Downloads folder: a
     * file of this build is moved into the lib folder (the bot finds it there). A file is
     * checked once it stopped changing; a web browser saves it under its name only when the
     * download is done, or (Firefox) fills it at the end.
     */
    private void watch(int gen, Thread previous) {
        if (!join(previous) || !current(gen))
            return;

        List<Path> folders = downloadFolders();
        log("waiting for the user's download in " + folders);
        Map<Path, String> seen = new HashMap<>(), checked = new HashMap<>();
        try {
            while (current(gen)) {
                for (Path folder : folders) {
                    try (DirectoryStream<Path> files = Files.newDirectoryStream(folder, FILE_GLOB)) {
                        for (Path file : files) {
                            if (!current(gen))
                                return;
                            BasicFileAttributes a = Files.readAttributes(file, BasicFileAttributes.class);
                            String stamp = a.size() + "/" + a.lastModifiedTime().toMillis();
                            boolean unchanged = stamp.equals(seen.put(file, stamp));
                            if (a.size() == 0 || !unchanged || stamp.equals(checked.get(file)))
                                continue;
                            checked.put(file, stamp);
                            if (!sha256.equalsIgnoreCase(hash(file))) {
                                log(file + " is not the browser of " + version + ", ignored");
                                String name = escape(file.getFileName().toString());
                                ui(gen, () -> {
                                    status.setText(waiting("The file <b>" + name + "</b> in your Downloads folder"
                                            + " is not the right version. Please "
                                            + (direct ? "press <b>Open download link</b> to download the right one."
                                            : "download the file from the page that opened.")));
                                    frame.pack();
                                });
                                continue;
                            }
                            if (!current(gen))
                                return;
                            Files.copy(file, part, StandardCopyOption.REPLACE_EXISTING);
                            install(part);
                            Files.deleteIfExists(file);
                            log("found the browser in " + file + ", moved it to " + target);
                            ui(gen, () -> showDone("The " + NAME + " you downloaded was found in "
                                    + escape(folder.toString()) + " and moved into the bot's lib folder."));
                            return;
                        }
                    } catch (IOException e) {
                        // no such folder, or a file that went away: look again next time
                    }
                }
                Thread.sleep(WATCH_INTERVAL_MS);
            }
        } catch (InterruptedException ignored) {
        } catch (Exception e) {
            log("waiting for the user's download failed: " + e);
        } finally {
            deletePart();
        }
    }

    /** The user's Downloads folder (its name depends on the desktop's language) and ~/Downloads. */
    private static List<Path> downloadFolders() {
        List<Path> folders = new ArrayList<>();
        String homeDir = System.getProperty("user.home");
        if (homeDir == null || !homeDir.startsWith("/")) // "?" without a passwd entry
            homeDir = System.getenv("HOME");
        if (homeDir == null)
            return folders;
        Path home = Paths.get(homeDir);
        try {
            Process p = new ProcessBuilder("xdg-user-dir", "DOWNLOAD").redirectErrorStream(true).start();
            String out = new String(p.getInputStream().readAllBytes(), StandardCharsets.UTF_8).trim();
            if (p.waitFor(5, TimeUnit.SECONDS) && p.exitValue() == 0 && out.startsWith("/")) {
                Path folder = Paths.get(out);
                if (!folder.equals(home)) // not configured
                    folders.add(folder);
            }
        } catch (Exception ignored) {
        }
        Path downloads = home.resolve("Downloads");
        if (!folders.contains(downloads))
            folders.add(downloads);
        return folders;
    }

    private static String hash(Path file) throws Exception {
        MessageDigest digest = MessageDigest.getInstance("SHA-256");
        try (InputStream in = Files.newInputStream(file)) {
            byte[] buffer = new byte[1 << 16];
            for (int n; (n = in.read(buffer)) != -1; )
                digest.update(buffer, 0, n);
        }
        return hex(digest.digest());
    }

    // --- window (event dispatch thread) ---

    /** Runs a window update of worker |gen|, unless a newer one or a stop came since. */
    private void ui(int gen, Runnable update) {
        if (headless)
            return;
        SwingUtilities.invokeLater(() -> {
            if (current(gen) && frame != null && frame.isDisplayable())
                update.run();
        });
    }

    private void createWindow() {
        frame = new JFrame(NAME + " download (Tanos API " + version + ")");
        frame.setDefaultCloseOperation(WindowConstants.DO_NOTHING_ON_CLOSE);
        frame.addWindowListener(this);
        setBotIcon();

        heading = new JLabel();
        progress = new JProgressBar(0, 1000);
        progress.setStringPainted(true);
        status = new JLabel(" ");
        body = new JPanel();
        body.setLayout(new BoxLayout(body, BoxLayout.Y_AXIS));
        buttons = new JPanel(new FlowLayout(FlowLayout.RIGHT, 8, 0));

        JPanel content = new JPanel(new BorderLayout(0, 14));
        content.setFocusable(true); // keeps the focus: no button is pressed by a stray Enter or space
        content.setBorder(BorderFactory.createEmptyBorder(18, 20, 14, 20));
        content.add(heading, BorderLayout.NORTH);
        content.add(body, BorderLayout.CENTER);
        content.add(buttons, BorderLayout.SOUTH);
        frame.setContentPane(content);
    }

    /** Gives the window (its dialogs take it over) DarkBot's icon from the bot's jar, instead of Java's. */
    private void setBotIcon() {
        URL icon = ClassLoader.getSystemResource("icon.png");
        if (icon == null)
            return;
        // on a scaled desktop Java (X11) shows its own icon instead of one of 256 screen pixels or more
        double scale = frame.getGraphicsConfiguration().getDefaultTransform().getScaleX();
        int size = 128;
        while (size * scale >= 256)
            size /= 2;
        Image image = new ImageIcon(icon).getImage().getScaledInstance(size, size, Image.SCALE_SMOOTH);
        frame.setIconImage(new ImageIcon(image).getImage()); // ImageIcon waits until it's scaled
    }

    /** Shows a step: a heading, its parts from top to bottom, and the buttons at the bottom. */
    private void view(String title, JComponent[] parts, JButton... actions) {
        heading.setText("<html><b><font size='+1'>" + title + "</font></b></html>");
        body.removeAll();
        for (int i = 0; i < parts.length; i++) {
            parts[i].setAlignmentX(0f);
            if (i > 0)
                body.add(Box.createVerticalStrut(10));
            body.add(parts[i]);
        }
        buttons.removeAll();
        for (JButton b : actions)
            buttons.add(b);
        buttons.setVisible(actions.length > 0);
        frame.getRootPane().setDefaultButton(null);
        body.revalidate();
        body.repaint();
        frame.pack();
        if (!frame.isVisible()) {
            frame.setLocationRelativeTo(null);
            frame.setVisible(true);
        }
        frame.toFront();
        frame.getContentPane().requestFocusInWindow();
    }

    /** The button for Enter. The look and feel may show it in bold: the window is sized again. */
    private void setDefault(JButton b) {
        frame.getRootPane().setDefaultButton(b);
        b.revalidate();
        frame.pack();
    }

    private void showDownloading() {
        downloading = true;
        signIn = false;
        progress.setIndeterminate(true);
        progress.setString("Connecting...");
        status.setText(" ");
        String why = missing
                ? "The bot needs the " + NAME + " to play, and it is not installed yet."
                : "The bot needs a new version of the " + NAME + " to play.";
        view("Downloading the " + NAME,
                new JComponent[] {
                        text(why + " It is downloading now.<br><br>"
                                + "<b>You don't need to do anything.</b> The bot starts by itself when the download"
                                + " is done."),
                        progress,
                        status,
                },
                button("Stop download", "Stops the download. The bot can't play until the " + NAME
                        + " is downloaded.", () -> {
                    stopDownload();
                    log("download stopped by the user");
                    showStopped();
                }),
                button("Download in web browser instead", "Only if this download doesn't work: "
                        + (direct ? "downloads the file with your web browser."
                        : "opens the download page in your web browser."), this::showManual));
    }

    private void showProgress(long received, long total, long elapsedNanos) {
        double seconds = elapsedNanos / 1e9;
        double speed = seconds > 0 ? received / seconds : 0;
        if (total > 0) {
            progress.setIndeterminate(false);
            progress.setValue((int) (received * 1000 / total));
            progress.setString(String.format("%.0f MB of %.0f MB (%d%%)", mb(received), mb(total), received * 100 / total));
            status.setText(speed > 0 && seconds > 2 ? "About " + duration((total - received) / speed) + " left" : " ");
        } else {
            progress.setString(String.format("%.0f MB", mb(received)));
        }
    }

    private void showStopped() {
        downloading = false;
        JButton again = button("Download again", "Starts the download again.", this::download);
        view("Download stopped",
                new JComponent[] {
                        text("The bot can't play without the " + NAME + ".<br><br>"
                                + "Press <b>Download again</b>, or download it with your web browser."),
                },
                again,
                button("Download in web browser", openTip(), this::showManual),
                button("Close", "Closes this window. The bot can't play without the " + NAME + ".", this::close));
        setDefault(again);
    }

    private void showFailed(String error) {
        downloading = false;
        JButton again = button("Try again", "Starts the download again.", this::download);
        view("Download failed",
                new JComponent[] {
                        text(escape(error) + "<br><br>"
                                + "Press <b>Try again</b>, or download it with your web browser."),
                },
                again,
                button("Download in web browser", openTip(), this::showManual),
                button("Close", "Closes this window. The bot can't play without the " + NAME + ".", this::close));
        setDefault(again);
    }

    private void showGithubLimit(String retryAfter) {
        downloading = false;
        signIn = true;
        String wait = retryAfter != null && retryAfter.matches("[1-9][0-9]{0,5}")
                ? "wait " + duration(Integer.parseInt(retryAfter)) : "wait some time";
        JButton github = button("Sign in to GitHub and download", "Opens the GitHub sign-in page in your web"
                + " browser and shows the next steps here.", this::showManual);
        view("GitHub download limit reached",
                new JComponent[] {
                        text("The " + NAME + " is stored on the website GitHub. GitHub limits downloads without an"
                                + " account, and the limit is reached for your internet connection.<br><br>"
                                + "<b>What to do:</b> press <b>Sign in to GitHub and download</b>. If you have no"
                                + " GitHub account, you can create one there for free.<br><br>"
                                + "Or " + wait + " and press <b>Try again</b>."),
                },
                github,
                button("Try again", "Starts the download again.", this::download),
                button("Close", "Closes this window. The bot can't play without the " + NAME + ".", this::close));
        setDefault(github);
    }

    private void showManual() {
        downloading = false;
        stopDownload();
        // GitHub opens the page (or starts the download) after the sign-in
        String first = signIn
                ? "https://github.com/login?return_to=" + URLEncoder.encode(pageUrl, StandardCharsets.UTF_8) : pageUrl;
        log("download with the web browser chosen by the user: " + first);
        open(first);
        startWatching();
        status.setText(waiting("Waiting for the file..."));

        JTextField folder = new JTextField(target.getParent().toString(), 30);
        folder.setEditable(false);
        JPanel folderRow = row(folder, button("Open lib folder", "Opens the bot's lib folder.",
                () -> open(target.getParent().toString())));
        folderRow.setMaximumSize(folderRow.getPreferredSize());

        List<String> steps = new ArrayList<>();
        if (signIn) {
            steps.add("The GitHub sign-in page opens in your web browser. If it doesn't, press"
                    + " <b>Open GitHub sign-in</b>.");
            steps.add("Sign in there. If you have no account, click <b>Create an account</b> on that page.");
        }
        if (direct) {
            steps.add((signIn ? "After that, your web browser" : "Your web browser opens and")
                    + " downloads the file. If it doesn't, press <b>Open download link</b>.");
        } else {
            steps.add((signIn ? "After that, the" : "The") + " download page opens in your web browser. If it"
                    + " doesn't, press <b>Open download page</b>.");
            steps.add("On that page, click <b>" + FILE_NAME + "</b>.");
        }
        steps.add("Wait until your web browser has downloaded it. <b>That's all:</b> the bot finds the file in your"
                + " Downloads folder and starts by itself.");
        StringBuilder list = new StringBuilder();
        for (int i = 0; i < steps.size(); i++)
            list.append(i > 0 ? "<br><br>" : "").append("<b>").append(i + 1).append(".</b> ").append(steps.get(i));

        JButton page = button(direct ? "Open download link" : "Open download page", openTip(), () -> open(pageUrl));
        view(signIn ? "Sign in to GitHub and download" : "Download with your web browser",
                new JComponent[] {
                        text(list.toString()),
                        signIn ? row(button("Open GitHub sign-in", "Opens the GitHub sign-in page in your web browser.",
                                () -> open(first)), page) : row(page),
                        text("<br>If your web browser saves files in another folder, move the file into the bot's"
                                + " lib folder:"),
                        folderRow,
                        status,
                },
                button("Download automatically instead", "Downloads the " + NAME + " here, without your web"
                        + " browser.", this::download),
                button("Close", "Closes this window. The bot still starts once the file is in its lib folder.",
                        this::close));
    }

    private void showDone(String what) {
        downloading = false;
        done = true;
        view("Done",
                new JComponent[] {
                        text(what + "<br><br>The bot starts it now. This window closes by itself."),
                });
        Timer timer = new Timer(3000, e -> frame.dispose());
        timer.setRepeats(false);
        timer.start();
    }

    private void close() {
        stopDownload();
        frame.dispose();
        if (!done)
            log("download window closed by the user: the bot starts the browser once " + target
                    + " is there (restart the bot to download it again)");
    }

    private String openTip() {
        return direct ? "Downloads the file with your web browser." : "Opens the download page in your web browser.";
    }

    private static String waiting(String html) {
        return "<html><div style='width: " + TEXT_WIDTH + "px'><br><i>" + html + "</i></div></html>";
    }

    private static JLabel text(String html) {
        return new JLabel("<html><div style='width: " + TEXT_WIDTH + "px'>" + html + "</div></html>");
    }

    private static JPanel row(JComponent... components) {
        JPanel row = new JPanel(new FlowLayout(FlowLayout.LEFT, 0, 0));
        for (int i = 0; i < components.length; i++) {
            if (i > 0)
                row.add(Box.createHorizontalStrut(8));
            row.add(components[i]);
        }
        return row;
    }

    private static JButton button(String text, String tooltip, Runnable action) {
        JButton b = new JButton(text);
        b.setToolTipText(tooltip);
        b.addActionListener(e -> action.run());
        return b;
    }

    /** Opens a web page or a folder with the desktop's default application. */
    private static void open(String what) {
        // xdg-open first: java.awt.Desktop needs GNOME libraries and isn't supported everywhere
        try {
            new ProcessBuilder("xdg-open", what)
                    .redirectErrorStream(true)
                    .redirectOutput(ProcessBuilder.Redirect.DISCARD)
                    .start();
            return;
        } catch (IOException ignored) {
        }
        try {
            if (Desktop.isDesktopSupported()) {
                if (what.startsWith("http"))
                    Desktop.getDesktop().browse(new URI(what));
                else
                    Desktop.getDesktop().open(new File(what));
                return;
            }
        } catch (Exception ignored) {
        }
        log("can't open " + what);
    }

    // --- helpers ---

    private static double mb(long bytes) {
        return bytes / (1024.0 * 1024.0);
    }

    private static String duration(double seconds) {
        long s = Math.max(1, Math.round(seconds));
        if (s < 60)
            return s + (s == 1 ? " second" : " seconds");
        long min = (s + 30) / 60;
        return min + (min == 1 ? " minute" : " minutes");
    }

    private static String hex(byte[] bytes) {
        StringBuilder sb = new StringBuilder(bytes.length * 2);
        for (byte b : bytes)
            sb.append(String.format("%02x", b));
        return sb.toString();
    }

    private static String escape(String text) {
        return text.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;");
    }
}
