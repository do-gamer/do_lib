import eu.darkbot.api.DarkTanos;

import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.function.BooleanSupplier;

/**
 * End-to-end scenarios against the real browser + flash plugin, driven through the JNI
 * library the same way DarkBot's TanosAdapter does. Prints one line per metric:
 *   RESULT <name> <value>
 */
public class TanosIT {

    static final DarkTanos tanos = new DarkTanos();
    static final List<String> failures = new ArrayList<>();
    static volatile java.awt.Window focusWindow; // DarkBot GUI stand-in (tanos.awt)

    static void result(String name, Object value) {
        System.out.println("RESULT " + name + " " + value);
    }

    static void check(boolean ok, String what) {
        if (!ok) failures.add(what);
        System.out.println((ok ? "  ok   " : "  FAIL ") + what);
    }

    /** Polls isValid() like the bot's main loop until cond is true; returns ms or -1. */
    static long waitFor(BooleanSupplier cond, long timeoutMs) throws InterruptedException {
        long start = System.nanoTime();
        while ((System.nanoTime() - start) / 1_000_000 < timeoutMs) {
            if (cond.getAsBoolean()) return (System.nanoTime() - start) / 1_000_000;
            Thread.sleep(100);
        }
        return -1;
    }

    static long waitValid(long timeoutMs) throws InterruptedException {
        return waitFor(tanos::isValid, timeoutMs);
    }

    static String cmdline(long pid) {
        try {
            byte[] b = Files.readAllBytes(Paths.get("/proc/" + pid + "/cmdline"));
            return new String(b, StandardCharsets.UTF_8).replace('\0', ' ');
        } catch (Exception e) {
            return "";
        }
    }

    static long browserPid() {
        return ProcessHandle.current().children()
                .filter(p -> cmdline(p.pid()).contains("darkbot_browser"))
                .mapToLong(ProcessHandle::pid).findFirst().orElse(-1);
    }

    static long flashPid() {
        return ProcessHandle.current().descendants()
                .filter(p -> {
                    String c = cmdline(p.pid());
                    return c.contains("--type=ppapi") && !c.contains("ppapi-broker");
                })
                .mapToLong(ProcessHandle::pid).max().orElse(-1);
    }

    /** Waits until the flash process is told this frame rate limit, and checks that it stays. */
    static boolean gameMaxFps(int fps) throws Exception {
        boolean ok = waitFor(() -> tanos.isValid() && sharedMaxFps() == fps, 5_000) >= 0;
        for (int i = 0; ok && i < 15; i++) {
            Thread.sleep(100);
            ok = tanos.isValid() && sharedMaxFps() == fps;
        }
        return ok;
    }

    /** max_fps in the shared memory of the flash process (tools/flash_ipc.h), -1: can't read it. */
    static int sharedMaxFps() {
        String code = "import ctypes as c; l = c.CDLL(None); l.shmat.restype = c.c_void_p; l.shmat.argtypes = [c.c_int, c.c_void_p, c.c_int]; "
                + "print(c.c_uint32.from_address(l.shmat(l.shmget(" + flashPid() + ", 0, 0), None, 0o10000) + 28).value)";
        try {
            Process p = new ProcessBuilder("python3", "-c", code).start();
            return Integer.parseInt(new String(p.getInputStream().readAllBytes()).trim());
        } catch (Exception e) {
            return -1;
        }
    }

    /** The game's ScreenManager: do_lib logs it when it installs ("[+] Screen 0x..."), 0: not found. */
    static long screenManager() {
        long address = 0, newest = 0;
        try (java.util.stream.Stream<Path> logs = Files.list(Paths.get("logs"))) {
            for (Path log : (Iterable<Path>) logs::iterator) {
                long modified = Files.getLastModifiedTime(log).toMillis();
                for (String line : Files.readAllLines(log, StandardCharsets.ISO_8859_1)) {
                    java.util.regex.Matcher m = java.util.regex.Pattern.compile("\\[\\+\\] Screen (?:0x)?([0-9a-fA-F]+)").matcher(line);
                    if (m.find() && modified >= newest) {
                        newest = modified;
                        address = Long.parseUnsignedLong(m.group(1), 16);
                    }
                }
            }
        } catch (Exception ignored) { }
        return address;
    }

    /**
     * moveShip, collectBox and the bot's checked calls: callMethodAsync doesn't wait for the game
     * thread, and the calls run there all the same. On the object do_lib takes for the screen manager
     * in the test game (TEST_SWF=the mock of test/fps_limit_1216): its method 53 runs Main.touch(),
     * which returns 777 and counts its calls in Main.touches. The mock calls it once a frame too, and
     * counts the frames in the next int, Main.frames (set to 0 every 5 s): touches - frames grows by
     * our calls. Main holds a pointer to the screen manager, the two ints are searched near those.
     */
    static void asyncCallTest() throws Exception {
        long screen = screenManager();
        result("screen_manager", Long.toHexString(screen));
        if (screen == 0) return;
        if (tanos.callMethod(screen, 53) != 777) {
            result("call_method_async_game", "not checked: not the mock game (TEST_SWF)");
            return;
        }
        long[] holders = tanos.queryLong(screen, 256);
        int n = 20, m = 13; // two counts, so no other pair of ints passes by chance

        // where touches is: its growth minus the next int's is n after n calls
        List<long[]> counters = new ArrayList<>();
        int right = 0;
        double syncMs = 0;
        for (int attempt = 0; attempt < 3 && counters.isEmpty(); attempt++) {
            byte[][] s0 = around(holders);
            long t0 = System.nanoTime();
            right = 0;
            for (int i = 0; i < n; i++) if (tanos.callMethod(screen, 53) == 777) right++;
            syncMs = ms(System.nanoTime() - t0) / n;
            byte[][] s1 = around(holders);
            for (int h = 0; h < holders.length; h++)
                for (int off : ourCalls(s0[h], s1[h], n)) counters.add(new long[] { h, off });
        }
        check(right == n, "callMethod: the game method's result (" + right + "/" + n + ")");
        check(!counters.isEmpty(), "callMethod: the calls counted in the game (" + counters.size() + " counters)");
        if (counters.isEmpty()) return;

        int accepted = 0;
        boolean executed = false;
        double asyncMs = 0;
        for (int attempt = 0; attempt < 3 && !executed; attempt++) {
            byte[][] s1 = around(holders);
            long t1 = System.nanoTime();
            accepted = 0;
            for (int i = 0; i < m; i++) if (tanos.callMethodAsync(screen, 53)) accepted++;
            asyncMs = ms(System.nanoTime() - t1) / m;
            Thread.sleep(300);
            byte[][] s2 = around(holders);
            for (long[] c : counters)
                executed |= ourCalls(s1[(int) c[0]], s2[(int) c[0]], m).contains((int) c[1]);
        }

        result("call_method_sync_game_avg_ms", String.format("%.2f", syncMs));
        result("call_method_async_game_avg_ms", String.format("%.3f", asyncMs));
        check(accepted == m, "callMethodAsync: accepted (" + accepted + "/" + m + ")");
        StringBuilder where = new StringBuilder();
        for (long[] c : counters) where.append(' ').append(Long.toHexString(holders[(int) c[0]] - AROUND + c[1]));
        check(executed, "callMethodAsync: executed on the game thread (counter at" + where + ")");
        check(asyncMs < syncMs, "callMethodAsync returns sooner than callMethod");
    }

    // Main's ints may come after all of its pointers (270 of them, ~2.2 KB)
    static final int AROUND = 1024, AFTER = 4096;

    /** The bytes around each address. */
    static byte[][] around(long[] addresses) {
        byte[][] out = new byte[addresses.length][];
        for (int i = 0; i < addresses.length; i++) out[i] = tanos.readBytes(addresses[i] - AROUND, AROUND + AFTER);
        return out;
    }

    /**
     * Offsets of the ints that grew by |calls| more than the next int, which counted frames: grew
     * (wasn't reset), by less than the ~300 ms the mock's time fields (last, lastT) grow meanwhile.
     * +-2: a read may land in a frame after ++frames and before its touch() (one at each end).
     */
    static List<Integer> ourCalls(byte[] before, byte[] after, int calls) {
        List<Integer> out = new ArrayList<>();
        java.nio.ByteBuffer a = java.nio.ByteBuffer.wrap(before).order(java.nio.ByteOrder.LITTLE_ENDIAN);
        java.nio.ByteBuffer b = java.nio.ByteBuffer.wrap(after).order(java.nio.ByteOrder.LITTLE_ENDIAN);
        for (int off = 0; off + 8 <= before.length; off += 4) {
            int frames = b.getInt(off + 4) - a.getInt(off + 4);
            if (frames > 0 && frames <= 100 && Math.abs(b.getInt(off) - a.getInt(off) - frames - calls) <= 2) out.add(off);
        }
        return out;
    }

    /** Open descriptors grouped by kind (socket, pipe, file path, ...), to locate leaks. */
    static String fdKinds() {
        java.util.Map<String, Integer> kinds = new java.util.TreeMap<>();
        try (java.util.stream.Stream<Path> fds = Files.list(Paths.get("/proc/self/fd"))) {
            fds.forEach(fd -> {
                try {
                    String target = Files.readSymbolicLink(fd).toString();
                    String kind = target.startsWith("/") ? target.replaceAll("[0-9]+", "N") : target.replaceAll(":\\[?[0-9]+\\]?", "");
                    kinds.merge(kind, 1, Integer::sum);
                } catch (Exception ignored) { }
            });
        } catch (Exception ignored) { }
        return kinds.toString();
    }

    // NativeAction encoding (eu.darkbot.api.utils.NativeAction)
    static long action(int message, int x, int y, boolean after) {
        long v = (x & 0xffffL) | ((long) (y & 0xffff) << 16) | ((long) (message & 0xffff) << 48);
        return after ? v | (1L << 63) : v;
    }

    // with a wParam: 1 for mouse actions (like DarkBot), the delta for NativeAction.MouseWheel
    static long action(int message, int wParam, int x, int y) {
        return action(message, x, y, false) | ((long) (wParam & 0xffff) << 32);
    }

    static List<String> readEvents(Path events) {
        try {
            return Files.exists(events) ? Files.readAllLines(events) : new ArrayList<>();
        } catch (Exception e) {
            return new ArrayList<>();
        }
    }

    /** Runs one input action and returns the events the page and the player reported for it. */
    static List<String> input(Path events, Runnable action) throws Exception {
        Files.deleteIfExists(events);
        action.run();
        Thread.sleep(700);
        return readEvents(events);
    }

    static void expectEvent(List<String> got, String regex, String what) {
        boolean ok = got.stream().anyMatch(l -> l.matches(regex));
        check(ok, what + ": " + regex + (ok ? "" : "  got " + got));
    }

    /**
     * Every mouse action, direct (DarkBot's Tanos adapter) and through postActions
     * (NativeAction), arrives where it was sent, as seen by the page and by the flash player.
     * Positions are game coordinates (CSS px): with XFT_DPI=192 the browser renders at scale 2
     * and the client has to convert them to window pixels.
     */
    static void mouseTest(String url, Path events) throws Exception {
        tanos.setData(url, "dosid=integrationtest", "", "");
        new Thread(tanos::createWindow).start();
        long valid = waitValid(90_000);
        result("launch_to_valid_ms", valid);
        long loaded = waitFor(() -> readEvents(events).stream().anyMatch(l -> l.startsWith("loaded")), 30_000);
        readEvents(events).stream().filter(l -> l.startsWith("loaded")).forEach(l -> result("page", l.substring(7).replace(' ', '_')));
        check(valid >= 0 && loaded >= 0, "browser launched and test page loaded");
        if (valid < 0 || loaded < 0) return;
        String dpi = System.getenv("XFT_DPI");
        if (dpi != null && !dpi.isEmpty()) {
            double scale = Integer.parseInt(dpi) / 96.0;
            String dpr = "dpr=" + (scale == Math.rint(scale) ? String.valueOf((int) scale) : String.valueOf(scale));
            check(readEvents(events).stream().anyMatch(l -> l.startsWith("loaded") && l.endsWith(dpr)),
                    "page renders at " + dpr + " (Xft.dpi " + dpi + ")");
        }
        Thread.sleep(3000); // the player runs its constructor (adds the listeners)

        // page, direct calls
        expectEvent(input(events, () -> tanos.mouseMove(100, 60)), "mousemove pad 100,60", "mouseMove");
        expectEvent(input(events, () -> tanos.mouseDown(110, 70)), "mousedown pad 110,70", "mouseDown");
        expectEvent(input(events, () -> tanos.mouseUp(110, 70)), "mouseup pad 110,70", "mouseUp");
        List<String> got = input(events, () -> tanos.mouseClick(120, 80));
        expectEvent(got, "mousedown pad 120,80", "mouseClick down");
        expectEvent(got, "mouseup pad 120,80", "mouseClick up");
        expectEvent(got, "click pad 120,80", "mouseClick click");

        // page, postActions
        expectEvent(input(events, () -> tanos.postActions(action(0x200, 1, 130, 90))), "mousemove pad 130,90", "action MOVE");
        got = input(events, () -> tanos.postActions(action(0x201, 1, 140, 100), action(0x202, 1, 140, 100)));
        expectEvent(got, "mousedown pad 140,100", "action DOWN");
        expectEvent(got, "mouseup pad 140,100", "action UP");
        expectEvent(input(events, () -> tanos.postActions(action(0x1FF, 1, 150, 110))), "click pad 150,110", "action CLICK");
        expectEvent(input(events, () -> tanos.postActions(action(0x20A, -120, 160, 120))), "wheel pad 160,120 1", "action WHEEL down");
        expectEvent(input(events, () -> tanos.postActions(action(0x20A, 120, 170, 130))), "wheel pad 170,130 -1", "action WHEEL up");

        // flash player at 360,20
        expectEvent(input(events, () -> tanos.mouseMove(410, 70)), "flash mouseMove 50,50 0", "flash mouseMove");
        got = input(events, () -> tanos.mouseClick(460, 120));
        expectEvent(got, "flash mouseDown 100,100 0", "flash mouseClick down");
        expectEvent(got, "flash mouseUp 100,100 0", "flash mouseClick up");
        expectEvent(got, "flash click 100,100 0", "flash mouseClick click");
        got = input(events, () -> tanos.postActions(action(0x201, 1, 480, 140), action(0x202, 1, 480, 140)));
        expectEvent(got, "flash mouseDown 120,120 0", "flash action DOWN");
        expectEvent(got, "flash mouseUp 120,120 0", "flash action UP");
        // the bot scrolls lists without moving the mouse there first (SettingsGui, dispatch
        // plugins); the player scrolls whatever is under its own mouse position
        got = input(events, () -> tanos.postActions(action(0x20A, -120, 560, 220)));
        expectEvent(got, "wheel swf 560,220 1", "flash action WHEEL down reaches the player");
        expectEvent(got, "flash mouseWheel 200,200 -\\d+", "flash action WHEEL down at its position");
        got = input(events, () -> tanos.postActions(action(0x20A, 120, 600, 260)));
        expectEvent(got, "flash mouseWheel 240,240 \\d+", "flash action WHEEL up at its position");
    }

    /**
     * GroupManager.sendInvite: focus the field (2 clicks), paste the name, click the button.
     * Repeated with a different name each time; with -Dtanos.awt=true a Swing window has the
     * keyboard focus first (like DarkBot's GUI), so the browser has to take it for typing.
     */
    static void pasteTest(String url, Path events) throws Exception {
        tanos.setData(url, "dosid=integrationtest", "", "");
        new Thread(tanos::createWindow).start();
        result("launch_to_valid_ms", waitValid(90_000));
        Thread.sleep(3000); // page loaded

        int runs = Integer.getInteger("tanos.pasteRuns", 5), ok = 0, focusOk = 0;
        for (int i = 0; i < runs; i++) {
            if (focusWindow != null) javax.swing.SwingUtilities.invokeAndWait(() -> { focusWindow.toFront(); focusWindow.requestFocus(); });
            Thread.sleep(500);
            Files.deleteIfExists(events);

            String name = "player" + (char) ('a' + i) + i + "x";
            tanos.pasteText(name,
                    action(0x1FF, 150, 115, false),
                    action(0x1FF, 150, 115, false),
                    action(0x1FF, 450, 115, true));
            Thread.sleep(4000);

            List<String> lines = Files.exists(events) ? Files.readAllLines(events) : new ArrayList<>();
            String invite = lines.stream().filter(l -> l.startsWith("invite value=")).findFirst().orElse("(no invite click)");
            System.out.println("PASTE " + name + " -> " + invite);
            if (lines.stream().filter(l -> l.startsWith("mousedown name")).count() >= 2) focusOk++;
            if (invite.equals("invite value=" + name)) ok++;
        }
        result("paste_runs_ok", ok + "/" + runs);
        check(focusOk == runs, "before-clicks reached the text field in every run");
        check(ok == runs, "full name typed and invite clicked in every run");
    }

    static long selfStat(String what) {
        try {
            if (what.equals("fds")) {
                try (java.util.stream.Stream<Path> fds = Files.list(Paths.get("/proc/self/fd"))) {
                    return fds.count();
                }
            }
            for (String line : Files.readAllLines(Paths.get("/proc/self/status")))
                if (line.startsWith(what + ":")) return Long.parseLong(line.replaceAll("[^0-9]", ""));
        } catch (Exception ignored) { }
        return -1;
    }

    /**
     * Busy-bot simulation: concurrent API use from several threads, periodic reload and
     * flash crash injection; reports resource usage over time to spot leaks.
     */
    static void stress(String url, long seconds) throws Exception {
        tanos.setData(url, "dosid=integrationtest", "", "");
        new Thread(tanos::createWindow).start();
        result("launch_to_valid_ms", waitValid(90_000));

        java.util.concurrent.atomic.AtomicBoolean running = new java.util.concurrent.atomic.AtomicBoolean(true);
        java.util.concurrent.atomic.AtomicLong ops = new java.util.concurrent.atomic.AtomicLong();
        java.util.concurrent.atomic.AtomicReference<Throwable> error = new java.util.concurrent.atomic.AtomicReference<>();
        List<Thread> workers = new ArrayList<>();
        Runnable[] jobs = {
            () -> { long[] f = tanos.queryBytes(new byte[] {'F', 'W', 'S'}, 1); if (f.length > 0) for (int i = 0; i < 2000; i++) tanos.readLong(f[0] + i); },
            () -> { tanos.mouseMove(200, 200); tanos.mouseClick(300, 300); },
            () -> { tanos.callMethod(0x7f0000001000L, 10, 1, 2); tanos.checkMethodSignature(0x7f0000001000L, 10, true, "x"); },
            () -> { tanos.sendNotification(0x7f0000001000L, "n", 1, 2); tanos.useItem(0, "item", 19); tanos.keyClick('B'); },
            () -> { tanos.setSize(1200, 800); tanos.postActions((0x1FEL << 48) | ((long) 'C' << 32)); tanos.sendText("hi"); },
            () -> { tanos.getCpuUsage(); tanos.getMemoryUsage(); tanos.setVisible(true); },
        };
        for (Runnable job : jobs) {
            Thread t = new Thread(() -> {
                while (running.get()) {
                    try { job.run(); ops.incrementAndGet(); Thread.sleep(5); }
                    catch (InterruptedException e) { return; }
                    catch (Throwable e) { error.compareAndSet(null, e); }
                }
            });
            t.setDaemon(true);
            t.start();
            workers.add(t);
        }

        long start = System.currentTimeMillis(), nextEvent = start + 60_000;
        int event = 0, invalid = 0, checks = 0;
        long minute = start;
        while (System.currentTimeMillis() - start < seconds * 1000) {
            checks++;
            if (!tanos.isValid()) invalid++;
            if (System.currentTimeMillis() > nextEvent) {
                // alternate: bot refresh / flash crash
                if (event++ % 2 == 0) tanos.reload();
                else { long f = flashPid(); if (f > 0) ProcessHandle.of(f).ifPresent(ProcessHandle::destroyForcibly); }
                nextEvent = System.currentTimeMillis() + 60_000;
            }
            if (System.currentTimeMillis() - minute >= 60_000) {
                minute = System.currentTimeMillis();
                System.gc();
                System.out.printf("STAT t=%ds ops=%d rss_kb=%d fds=%d threads=%d invalid=%d/%d%n",
                        (minute - start) / 1000, ops.get(), selfStat("VmRSS"), selfStat("fds"), selfStat("Threads"), invalid, checks);
                System.out.println("FDS " + fdKinds());
            }
            Thread.sleep(100);
        }
        running.set(false);
        for (Thread t : workers) t.join(5000);
        result("stress_ops", ops.get());
        result("stress_events", event);
        result("stress_invalid_checks", invalid + "/" + checks);
        long settle = waitValid(90_000);
        result("stress_valid_at_end_ms", settle);
        check(error.get() == null, "no exceptions from JNI calls" + (error.get() != null ? ": " + error.get() : ""));
        check(settle >= 0, "valid at the end of the stress run");
    }

    /** Region statistics of a process: readable total, anonymous writable, file backed. */
    static void mapsSummary(long pid) {
        try {
            long readable = 0, anonRw = 0, fileRo = 0, fileRw = 0, biggest = 0;
            int regions = 0;
            for (String line : Files.readAllLines(Paths.get("/proc/" + pid + "/maps"))) {
                String[] f = line.trim().split("\\s+");
                String[] range = f[0].split("-");
                long size = Long.parseUnsignedLong(range[1], 16) - Long.parseUnsignedLong(range[0], 16);
                String perms = f[1];
                String name = f.length > 5 ? f[5] : "";
                regions++;
                if (perms.charAt(0) != 'r') continue;
                readable += size;
                biggest = Math.max(biggest, size);
                if (name.startsWith("/")) {
                    if (perms.charAt(1) == 'w') fileRw += size; else fileRo += size;
                } else if (perms.charAt(1) == 'w') anonRw += size;
            }
            result("flash_maps", String.format("regions=%d readable=%dMB anon_rw=%dMB file_ro=%dMB file_rw=%dMB biggest=%dMB",
                    regions, readable >> 20, anonRw >> 20, fileRo >> 20, fileRw >> 20, biggest >> 20));
        } catch (Exception e) {
            result("flash_maps", "error " + e);
        }
    }

    static double ms(long nanos) {
        return nanos / 1_000_000.0;
    }

    public static void main(String[] args) throws Exception {
        String url = args[0];
        byte[] swfHeader = Files.readAllBytes(Paths.get(args[1]));
        swfHeader = Arrays.copyOf(swfHeader, 64);

        if (Boolean.getBoolean("tanos.awt")) {
            // like DarkBot: a Swing GUI is running, AWT owns its own X connection/error handler
            javax.swing.SwingUtilities.invokeAndWait(() -> {
                javax.swing.JFrame frame = new javax.swing.JFrame("DarkBot GUI stand-in");
                frame.setSize(300, 200);
                frame.setVisible(true);
                focusWindow = frame;
            });
            result("awt", "loaded");
        }

        result("api_version", tanos.getVersion());

        if (args.length > 3 && args[2].equals("--paste-test")) {
            pasteTest(url, Paths.get(args[3]));
            finish();
        }

        if (args.length > 3 && args[2].equals("--mouse-test")) {
            mouseTest(url, Paths.get(args[3]));
            finish();
        }

        if (args.length > 3 && args[2].equals("--stress")) {
            stress(url, Long.parseLong(args[3]));
            finish();
        }

        if (args.length > 3 && args[2].equals("--soak")) {
            // keep the client running like the bot's main loop does, watch validity
            tanos.setData(url, "dosid=integrationtest", "", "");
            new Thread(tanos::createWindow).start();
            result("launch_to_valid_ms", waitValid(90_000));
            long end = System.currentTimeMillis() + Long.parseLong(args[3]) * 1000;
            int invalid = 0, checks = 0;
            while (System.currentTimeMillis() < end) {
                checks++;
                if (!tanos.isValid()) invalid++;
                Thread.sleep(100);
            }
            result("soak_invalid_checks", invalid + "/" + checks);
            mapsSummary(flashPid());
            byte[] absent = {(byte) 0x9a, 0x13, 0x77, (byte) 0xe1, 0x55, 0x02, (byte) 0xc4, 0x3b, 0x61, (byte) 0xd8, 0x0f, 0x2e};
            for (int i = 0; i < 3; i++) {
                long q = System.nanoTime();
                long[] r = tanos.queryBytes(absent, 1);
                result("full_scan_ms_" + i, String.format("%.1f (found %d)", ms(System.nanoTime() - q), r.length));
            }
            finish();
        }

        if (args.length > 4 && args[2].equals("--hold")) {
            // display test (tests/display/run.sh): keep the client running like the bot's main
            // loop does (isValid every 100 ms) until the stop file appears; validity changes are
            // logged with their time so they can be matched to the test phases
            Path stop = Paths.get(args[3]);
            long end = System.currentTimeMillis() + Long.parseLong(args[4]) * 1000;
            tanos.setData(url, "dosid=integrationtest", "", "");
            new Thread(tanos::createWindow).start();
            long valid = waitValid(90_000);
            result("launch_to_valid_ms", valid);
            check(valid >= 0, "browser launched and flash process found");
            int invalid = 0, checks = 0;
            boolean wasValid = true;
            while (valid >= 0 && System.currentTimeMillis() < end && !Files.exists(stop)) {
                boolean ok = tanos.isValid();
                checks++;
                if (!ok) invalid++;
                if (ok != wasValid) {
                    System.out.println("EVENT " + (ok ? "valid" : "invalid") + " " + System.currentTimeMillis());
                    wasValid = ok;
                }
                Thread.sleep(100);
            }
            result("hold_invalid_checks", invalid + "/" + checks);
            finish();
        }

        if (args.length > 2 && args[2].equals("--launch-and-wait")) {
            // used to test cleanup when the bot is killed (-9)
            tanos.setData(url, "dosid=integrationtest", "", "");
            new Thread(tanos::createWindow).start();
            System.out.println("RESULT launch_only_valid_ms " + waitValid(90_000));
            Thread.sleep(Long.MAX_VALUE);
        }

        // --- launch ---
        tanos.setData(url, "dosid=integrationtest", "", "");
        Thread api = new Thread(tanos::createWindow, "API thread");
        api.setDaemon(true);
        api.start();
        long launchMs = waitValid(90_000);
        result("launch_to_valid_ms", launchMs);
        check(launchMs >= 0, "browser launched and flash process found");
        if (launchMs < 0) {
            finish();
            return;
        }
        Thread.sleep(3000); // let the SWF run (JIT + GC activity)

        // --- Java child processes keep working (no stolen SIGCHLD / exit codes) ---
        int wrongExit = 0;
        for (int i = 0; i < 20; i++) {
            Process p = new ProcessBuilder("sh", "-c", "exit 7").start();
            if (p.waitFor() != 7) wrongExit++;
        }
        result("java_child_wrong_exit_codes", wrongExit + "/20");
        check(wrongExit == 0, "Process.waitFor() exit codes intact after browser launch");

        // --- memory access in the flash process ---
        long q0 = System.nanoTime();
        long[] found = tanos.queryBytes(Arrays.copyOf(swfHeader, 24), 4);
        result("query_bytes_ms", String.format("%.1f", ms(System.nanoTime() - q0)));
        result("query_bytes_found", found.length);
        check(found.length > 0, "queryBytes finds the SWF in flash memory");
        if (found.length > 0) {
            byte[] read = tanos.readBytes(found[0], 24);
            check(Arrays.equals(read, Arrays.copyOf(swfHeader, 24)), "readBytes returns the same bytes");
            byte[] buf = new byte[64];
            tanos.readBytes(found[0], buf, 8);
            check(buf[0] == 'F' && buf[8] == 0, "readBytes(buf, len) reads only len bytes");
            try {
                tanos.readBytes(found[0], new byte[4], 16);
                check(true, "readBytes(buf, len > buf.length) doesn't throw");
            } catch (Throwable e) {
                check(false, "readBytes(buf, len > buf.length) doesn't throw: " + e);
            }

            int n = 200_000;
            long r0 = System.nanoTime();
            for (int i = 0; i < n; i++) tanos.readInt(found[0] + (i & 7));
            result("read_int_ns", String.format("%.0f", (System.nanoTime() - r0) / (double) n));
        }
        check(tanos.readLong(0x10) == 0, "reading an invalid address returns 0");

        // --- direct game calls while do_lib's game hooks are not installed (no game loaded) ---
        int sigGarbage = 0;
        long c0 = System.nanoTime();
        for (int i = 0; i < 3; i++) {
            int r = tanos.checkMethodSignature(0x7f0000001000L, 10, false, "26(267726?2?)42407911700");
            if (r == 0 || r > 1) sigGarbage++; // 0 would throw InvalidNativeSignature in the bot
        }
        result("check_signature_avg_ms", String.format("%.1f", ms(System.nanoTime() - c0) / 3));
        result("check_signature_bad_results", sigGarbage + "/3");
        check(sigGarbage == 0, "checkMethodSignature never reports 'invalid' on transport failure");

        long m0 = System.nanoTime();
        for (int i = 0; i < 3; i++) tanos.callMethod(0x7f0000001000L, 10, 1, 2);
        result("call_method_avg_ms", String.format("%.1f", ms(System.nanoTime() - m0) / 3));

        long a0 = System.nanoTime();
        boolean asyncAccepted = false;
        for (int i = 0; i < 3; i++) asyncAccepted |= tanos.callMethodAsync(0x7f0000001000L, 10, 1, 2);
        result("call_method_async_avg_ms", String.format("%.2f", ms(System.nanoTime() - a0) / 3));
        result("call_method_async_accepted", asyncAccepted); // only with a game (TEST_SWF)

        long k0 = System.nanoTime();
        for (int i = 0; i < 3; i++) tanos.keyClick('A');
        result("key_click_legacy_avg_ms", String.format("%.1f", ms(System.nanoTime() - k0) / 3));

        long s0 = System.nanoTime();
        for (int i = 0; i < 3; i++) tanos.sendNotification(0x7f0000001000L, "MapAssetNotificationTRY_TO_SELECT_MAPASSET", 1, 2, 3);
        result("select_entity_avg_ms", String.format("%.1f", ms(System.nanoTime() - s0) / 3));

        // --- browser commands (unix socket) ---
        long b0 = System.nanoTime();
        for (int i = 0; i < 20; i++) tanos.setSize(1000 + i, 700);
        result("browser_command_avg_ms", String.format("%.2f", ms(System.nanoTime() - b0) / 20));

        long keyAction = (0x1FEL << 48) | ((long) 'Q' << 32);
        long p0 = System.nanoTime();
        tanos.postActions(keyAction);
        result("post_action_key_ms", String.format("%.2f", ms(System.nanoTime() - p0)));
        // queued: the tick doesn't wait for the batch (3 actions, 50 ms apart)
        long p1 = System.nanoTime();
        tanos.postActions(action(0x200, 1, 200, 200), action(0x200, 1, 210, 210), action(0x200, 1, 220, 220));
        double batchMs = ms(System.nanoTime() - p1);
        result("post_actions_batch_ms", String.format("%.1f", batchMs));
        check(batchMs < 50, "postActions doesn't wait for its batch");

        // --- X11 input ---
        long x0 = System.nanoTime();
        for (int i = 0; i < 200; i++) tanos.mouseMove(100 + i, 100 + i);
        result("mouse_move_avg_ms", String.format("%.3f", ms(System.nanoTime() - x0) / 200));
        long x1 = System.nanoTime();
        for (int i = 0; i < 50; i++) tanos.mouseClick(300, 300);
        result("mouse_click_avg_ms", String.format("%.3f", ms(System.nanoTime() - x1) / 50));

        result("cpu_usage", String.format("%.1f", tanos.getCpuUsage()));
        result("memory_usage_mb", tanos.getMemoryUsage());

        // --- frame rate limit: the bot's setting, a low one while the window is hidden ---
        // with a game installed, the made-up addresses above have crashed flash: wait for the new one
        if (waitFor(() -> tanos.isValid() && sharedMaxFps() >= 0, 8_000) < 0) {
            result("frame_rate_limit", "not checked: no game installed (TEST_SWF)");
            tanos.setMaxFps(30);
            tanos.setVisible(false);
            check(tanos.isValid(), "setMaxFps() and a hidden window without a game: still valid");
            tanos.setVisible(true);
            tanos.setMaxFps(0);
        } else {
            check(gameMaxFps(0), "no frame rate limit by default");
            tanos.setMaxFps(30);
            check(gameMaxFps(30), "setMaxFps(30) reaches the flash process");
            tanos.setVisible(false);
            check(gameMaxFps(15), "hidden window: 15 FPS");
            tanos.setMaxFps(5);
            check(gameMaxFps(5), "hidden window: the bot's own limit when it's lower");
            tanos.setMaxFps(0);
            check(gameMaxFps(15), "hidden window: 15 FPS without a limit of the bot");
            tanos.setVisible(true);
            check(gameMaxFps(0), "window shown: no limit again");
            asyncCallTest();
        }

        // --- health check & recovery ---
        long oldFlash = flashPid();
        long f0 = System.nanoTime();
        tanos.reload();
        long reloadMs = waitFor(() -> tanos.isValid() && flashPid() > 0 && flashPid() != oldFlash, 90_000);
        result("reload_to_valid_ms", reloadMs >= 0 ? (System.nanoTime() - f0) / 1_000_000 : -1);
        check(reloadMs >= 0, "reload(): valid again with a new flash process");

        long flash = flashPid();
        if (flash > 0) {
            ProcessHandle.of(flash).ifPresent(ProcessHandle::destroyForcibly); // SIGKILL
            long k = waitFor(() -> tanos.isValid() && flashPid() > 0 && flashPid() != flash, 90_000);
            result("flash_crash_to_valid_ms", k);
            check(k >= 0, "flash process crash: recovered");
        }

        long browser = browserPid();
        if (browser > 0) {
            ProcessHandle.of(browser).ifPresent(ProcessHandle::destroyForcibly); // SIGKILL
            long k = waitFor(() -> tanos.isValid() && browserPid() > 0 && browserPid() != browser, 120_000);
            result("browser_crash_to_valid_ms", k);
            check(k >= 0, "browser process crash: recovered");
        }

        long zombies = ProcessHandle.current().children()
                .filter(p -> {
                    try {
                        String stat = new String(Files.readAllBytes(Paths.get("/proc/" + p.pid() + "/stat")));
                        return stat.substring(stat.lastIndexOf(')') + 2).startsWith("Z");
                    } catch (Exception e) {
                        return false;
                    }
                }).count();
        result("zombie_children", zombies);
        check(zombies == 0, "no zombie browser processes");

        finish();
    }

    static void finish() {
        System.out.println(failures.isEmpty() ? "ALL CHECKS PASSED" : "FAILED CHECKS: " + failures);
        System.exit(failures.isEmpty() ? 0 : 1);
    }
}
