# Tanos API lib build and test guide

## Goal
Build all required artifacts with one command:

```bash
./build.sh -b -d
```

`-d` builds the native library in Docker with an Ubuntu 20.04 toolchain so it runs on
all common distributions (see [Portability](#portability)). Without `-d` the library is
built with the host toolchain and may require a newer glibc than your users have; the build
prints a warning in that case.

Expected output files:

- `browser/dist/darkbot_browser_linux.AppImage`
- `build/client/DarkTanos.so`

`DarkTanos.so` is the one native library for both sides: the bot's JVM loads it (JNI), and
the bot client preloads the same file into the browser (`LD_PRELOAD`), where its do_lib part
(`do_lib/`, built into it) hooks flash. Only the JNI entry points and do_lib's `dlopen`
interposer are exported (`client/exports.map`); the bot client is created in `JNI_OnLoad`,
so nothing of it runs in the browser's processes.

do_lib also fixes how flash draws textures with alpha (DXT5) in this browser: flash looks for
the GL extension `GL_CHROMIUM_texture_compression_dxt5`, which Chromium renamed to
`GL_ANGLE_texture_compression_dxt5`. Without the fix the glows of boxes and other effects show
up as rectangles and stray bars. The plugin file itself stays unmodified.

## Prerequisites (Linux)

- `cmake` and a C++ toolchain (`gcc/g++`, `make`)
- a JDK 11+ (`jni.h`, and `javac` for the browser download window)
- `strip` (usually from `binutils`)
- `nvm` installed (`~/.nvm/nvm.sh` must exist)
- Node.js version from `browser/.nvmrc` (the script runs `nvm use || nvm install`)
- `npm`
- `docker` (only for `-d`, recommended for builds you distribute)

## Build libs + browser

From repo root:

```bash
./build.sh -b
```

What this does:

1. Builds browser AppImage in `browser/dist/` (`-b`)
2. Configures/builds CMake project in `build/` (optimized `-O2`, LTO; in Docker with `-d`)
3. Renames `build/client/libDarkTanos.so` to `build/client/DarkTanos.so`
4. Strips symbols from `DarkTanos.so`
5. Reports the minimum glibc version the library needs
6. Runs `./copy.sh` automatically if that file exists and is executable

Flags: `-c` clean build, `-b` build the browser, `-d` portable build in Docker,
`--no-copy` skip `copy.sh` (e.g. test builds), `--browser-url <url>` download the browser
from your own URL (see [Browser from your own URL](#browser-from-your-own-url)).

## DarkBot build requirements

Your DarkBot base must be:

- Latest changes from: <https://github.com/darkbot-reloaded/DarkBot>
- Including PR: <https://github.com/darkbot-reloaded/DarkBot/pull/493>

Or simply use the `dev` branch from my fork with this PR already merged: <https://github.com/do-gamer/DarkBot/tree/dev>

After building, copy these files into your DarkBot `lib` directory:

- `browser/dist/darkbot_browser_linux.AppImage`
- `build/client/DarkTanos.so`

You can copy them manually, or use `copy.sh` as described below. Users of a release only
need `DarkTanos.so`: the browser is downloaded at the first start (see
[Browser download](#browser-download)).

### Important: prevent lib overwrite in DarkBot

In DarkBot `LibSetup`, disable/skip logic that overwrites `DarkTanos.so` in the bot `lib`
directory. This is required so your locally built version remains in use.

## Set executable permission for AppImage

```bash
chmod +x browser/dist/darkbot_browser_linux.AppImage
```

## Optional copy helper

If you want automatic copy to your DarkBot `lib` folder after each build:

1. Copy `copy.sh.example` to `copy.sh`
2. Set destination path (`DEST`) in `copy.sh`
3. Make it executable:

```bash
cp copy.sh.example copy.sh
chmod +x copy.sh
```

Then `./build.sh -b` will copy artifacts automatically. Each file is copied next to the old
one and renamed over it: writing into `DarkTanos.so` while the bot runs it would crash the
bot. The next browser launch uses the new library; the bot's own part needs a bot restart.

## Quick verification / smoke test

Check artifacts exist:

```bash
ls -lh \
  browser/dist/darkbot_browser_linux.AppImage \
  build/client/DarkTanos.so
```

Check library dependencies resolve:

```bash
ldd build/client/DarkTanos.so
```

Optional AppImage smoke check:

```bash
./browser/dist/darkbot_browser_linux.AppImage --appimage-version
```

Started by hand (no arguments), the browser is a plain game browser: it can
be minimized and closed, and it has no command socket and no automatic reloads. The lib starts
it with `--ipc-path` and `--parent-pid`, which turn on the lib mode: the window can't be
minimized or closed, the lib sends commands over the socket, failed page loads are retried,
and the browser exits together with the bot.

## Tests

```bash
# native tests: flash IPC protocol, /proc + memory utilities, browser command channel,
# command server fuzzing
tests/run_tests.sh

# end-to-end: real JVM + DarkTanos.so + AppImage + pepper flash under Xvfb (Docker)
tests/integration/run.sh              # without FUSE (AppImage extract-and-run mode)
tests/integration/run.sh "" fuse      # with FUSE

# the built library loads on Ubuntu 20.04-24.04, Mint 21-22, Debian 11-12, Fedora, Arch
tests/distro/run.sh
```

Integration test options (environment variables for `tests/integration/run.sh`):

| Variable | Effect |
|---|---|
| `TEST_SWF=/path/main.swf` | load a real game client instead of the generated test SWF |
| `SOAK_SECONDS=N` | keep the client running N seconds, report validity and memory scan speed |
| `STRESS_SECONDS=N` | busy-bot simulation: concurrent API use, periodic refresh/crash injection, resource stats per minute |
| `JAVA_PRELOAD=...libasan.so.6` + `ASAN_OPTIONS=...` | run with a sanitizer-instrumented `DarkTanos.so` |

Sanitizer builds of the native tests: configure with
`-DBUILD_TESTS=ON -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined"` (or `thread`) into a
`build-*` directory.

The native tests use the production IPC server (`do_lib/ipc.cpp`) and client
(`client/flash_ipc_client.cpp`) against a simulated game thread, and the production
browser command server (`browser/src/command_server.js`) in Node.

### Display power test (screen off / locked)

An unattended bot runs with the session locked and the display powered off. The game must
keep its speed then: with GPU vsync, Xorg paces every frame at 1 Hz while no display is on
(the game thread ticked every 1-3 s, ping climbed and IPC calls timed out until the screen
woke up). The browser therefore runs with `--disable-gpu-vsync`. This test guards it; it
must run on the real desktop (X11 with DPMS: Xvfb has no display power states):

```bash
tests/display/run.sh                # test SWF via the real bot path: JVM + DarkTanos.so + AppImage + do_lib
tests/display/run.sh ../bot/lib     # the same with the libs from another directory
tests/display/run.sh --game         # the game of the bot running right now (logged in), nothing is launched
```

Phases: visible, display off, lock screen, lock screen + display off (the overnight state),
display on. The screen goes dark during the test; don't touch mouse or keyboard (that
wakes the display, those seconds don't count; Ctrl+C restores the display). Each phase must
keep >= 80% of the visible frame rate with no gap over 250 ms (500 ms with `--game`). The
test SWF renders through Stage3D in `wmode=direct` like the game and reports every frame
of the player's main thread; `--game` reads do_lib's game-thread heartbeat from its shared
memory (read-only). Expected result with vsync (the bug) vs. the fix:

```
phase           display  frames/s  worst gap        phase           display  frames/s  worst gap
display_off     off             1    1998 ms        display_off     off            60      18 ms
lock_screen+off off             1    1999 ms        lock_screen+off off            60      18 ms
```

| Variable | Effect |
|---|---|
| `PHASE_SECONDS=20` / `OFF_SECONDS=20` | phase lengths; e.g. `OFF_SECONDS=1800` for a 30 minute soak with the display off |
| `REAL_LOCK=1` | lock with the real screen locker (`LOCK_CMD=...` to override) instead of a covering window; unlock yourself at the end |
| `GAP_LIMIT_MS=...` | longest allowed gap between two game-thread frames |
| `KEEP_WORK=1` | keep the logs also when the test passes |

The test also warns when closing the lid or idling suspends the laptop: a suspended laptop
stops the bot completely, no browser setting can help there (set the lid action to blank /
do nothing).

Without vsync, frames are paced by Chromium alone: with the window visible the player gets
~59 instead of 60 frames/s (one ~35 ms frame per second); CPU use is unchanged.

## Portability

- The library built with `-d` needs glibc 2.18+ and links libstdc++/libgcc statically; the only
  runtime dependencies are `libX11` and `libXext` (present on any desktop).
- The AppImage normally mounts itself with FUSE 2. Distributions that don't ship
  `libfuse.so.2` (Ubuntu 22.04+, Mint 21+, Fedora, ...) are detected and the browser runs in
  extract-and-run mode automatically; the same fallback kicks in if mounting fails.
- The browser is started with `--no-sandbox` (required where unprivileged user namespaces
  are restricted, e.g. Ubuntu 24.04).
- X11 or XWayland is required for window control and mouse input (`DISPLAY` set).

## Diagnostics

Logs are written to `logs/<start time>_TanosApi.log` (bot client, browser and flash
process share one file). Set `TANOS_DEBUG=1` in the bot's environment to also log flash
hook activity (JIT verifications, GC chunk frees).

do_lib works around memory leaks of the game client (`do_lib/leak_cleaner.cpp`), on the
game thread, using the game's own methods. At start it logs the parts it runs
(`[cleaner] ready: ships, markers, ...`), then once a minute one line with what each part
released in that minute and the GC heap in use:

```
[cleaner] ships:101, particles:5, renders:262, tooltips:1, logs:1, tweens:4225 (GC heap 536 MB)
```

With `TANOS_DEBUG=1` each part gets its own line, with its total since start:

```
[cleaner: tweens] unlinked 4225 finished tweens (274346 in total)
[cleaner: markers] disposed 1 out of range markers, empty marker containers, heat seeking rocket markers (29 in total)
[cleaner] GC heap used 536 MB
```

| Part | Leak |
|---|---|
| `ships` | dead ships kept alive by their HUD's lock listener; ship 3D views stay registered on shared animation nodes; the HUD view of an ended warning (low HP, radiation) is never taken off the HUD, keeping its effect alive; 2D client: every entity hit near the hero stays a key of the damage clip counts, and every 2D ship view keeps its hover setting listener (and its ship); at max 3D effects quality every scatter laser effect keeps its settings listener, and with it its ship's 3D view; every P.E.T. Locator gear selection leaves its arrow view (and its effect) in the hero's HUD until the map reloads |
| `markers` | out of range markers are never disposed (2D client: their views, on the hero's position signal); an out of range effect that hit the marker limit leaves its empty marker container on the map for good, and stays in the map view's update list until the next map change (it moves that container with the hero every frame; about 10 an hour on one map); heat seeking rocket markers are never disposed |
| `particles` | particle effect clones are never disposed: repair robots' sparks; a ship's engine and speed buff effects when its view goes (they stay on the shared particle geometry for the whole session); the lock marker clones cached per lock type, dropped on map change; the shockwave of a burning trail's explosion (map 5-4) has no end, so every one stays in the map view, updated and drawn every frame, until the map reloads |
| `cannons` | cannon shot effects stay registered on the attacking ship and the effect views |
| `meshes` | pooled rocket meshes are never disposed when the game clears its pools (map change), and the cached laser, rocket and marker meshes are dropped on map change without being disposed; every map makes two unused debug axes meshes that stay on away3d's default material (the 2D client keeps all of them) |
| `models` | disposed 3D models and textures stay referenced by their loader's use counter |
| `materials` | material managers never dispose their prototype material |
| `lights` | disposed materials stay registered on the shared light picker (x-ray materials, outline passes), and so do the passes of shader methods removed from a material (effect outlines); a particle template the cache drops at a map reset (every revive) stays on the particle light picker with its meshes and geometries |
| `zones` | poison/radiation zone tiles and their materials are never disposed |
| `renders` | render list entries past the last frame keep removed 3D objects alive |
| `tooltips` | tooltips of discarded action bar elements, help texts of discarded video windows |
| `countdowns` | countdowns of dropped assembly recipes and boosters keep running (and alive); a countdown (server events, news) that changes its step leaves its old interval running; a removed timer icon (battle station, crate, plague) keeps counting and keeps its HUD and entity |
| `lists` | UI components renamed after they registered (list items) stay in the UI registry under their old name |
| `news` | every command center news reload adds a duplicate of every news to the per-event lists |
| `features` | every map change and revive adds one more space search listener of the features menu (its red dot) and never removes the old ones: each change of the space search data runs all of them; the battle pass window gets its data again at every revive and adds it to the old: the quests stay in its list, the reward pictures of the key exchange pile up in their rows, and their slide shows never stop |
| `logs` | the gate builder's log keeps a line (clip, text, tooltip) for every spin result; every map change registers a new log window mediator, and the ignored duplicate keeps its listeners on the log window; the builder's hidden Kronos view sets its text again on every gate part a spin adds, and each time Flash keeps two lines of it in its own memory (about 2 MB a build) |
| `tweens` | finished GreenSock tweens keep their old list links (chains of dead ships); a 2D map asset that leaves kills the tweens of its views but not their looping timelines, which stay on the root timeline for good; a map background element (planets, event objects) never disposes its animated view, so every map reload (a map change or a revive) leaves its looping timelines and their views there too |
| `downloads` | the game never resets a file's download try counter, so after a few downloads of a model (again after map changes) one failed download is final and the ship stays a 2D placeholder; every lazy loader whose download succeeded stays in the asset proxy's loader list; every downloaded 3D model stays, already disposed, in the list of downloads to unload at the next map change (about 700 an hour on one map) |
| `sounds` | with sound effects on, the sound channel of every shot of the hero's lasers and rockets stays in the game's list of playing sounds until the next map change |

`tooltips`, `lists`, `sounds`, the dead ships of `ships`, the 2D views and the empty out of range effects of `markers` and the debug
axes of `meshes` run every 15 s, the others hook the game method where the leak starts. If a game
update changes the classes a part relies on, it logs `[cleaner: <part>] disabled: <reason>` and
stays off; a part that cleans several things logs
`[cleaner: <part>] not cleaned: <what> (<reason>)` for the one it can't and cleans the rest.

The game classes and members the cleaner uses are found by name, or on a client without the
names (obfuscated) by structure: a fingerprint of each class that renaming doesn't change
(`do_lib/game_layout.cpp`, table `SPECS` in `do_lib/leak_cleaner.cpp`). Each start checks the
table against the client:

```
[cleaner] layout: 223 of 223 found by name, the structure table finds 223 of them (15218 classes, 30 ms)
```

When a client update changes those classes, the line names them: start once with
`TANOS_DEBUG=1` and paste the table it logs into `SPECS`. `TANOS_LAYOUT_BY_STRUCTURE=1` ignores
the names (tests the structure lookup).

Leftover shared memory segments from older versions (killed flash processes) can be
listed with `ipcs -m` (1024 byte segments with `nattch 0`) and removed with `ipcrm -m <id>`.

## Frame rate limit

The fewer frames the game draws, the less CPU it takes. The limit is the bot's "Max FPS in-game"
setting; while the bot hides the browser window the game runs at 15 FPS, or at the bot's limit
if that is lower. Once the window is shown again, so is the normal rate.

do_lib (`do_lib/frame_limiter.cpp`) sets Flash's own `stage.frameRate`. Flash's timers and
sockets don't depend on it, so the game keeps answering the server as before. Below 50 FPS the
bot's calls (move, select, ...) run on a 20 ms Flash timer between the frames instead of waiting
for the next one. Below 15 FPS the game's own check for a slow computer is skipped: it would
lower the graphics quality and open a help window.

Ships move on the map once per frame, for the bot too: at 10 FPS and less it works with old
positions and can get speeds wrong. That's why a hidden window doesn't go lower by itself
(`HIDDEN_MAX_FPS` in `client/bot_client.cpp`). A lower "Max FPS in-game" saves more CPU and
applies to the hidden window too.

The Tanos log has a line for every change:

```
[fps] limited to 15 FPS
[fps] no limit, 60 FPS
```

If a game update breaks it, the log says `[fps] can't limit the frame rate: <reason>` and the
game runs at its own rate.

## Browser download

`DarkTanos.so` has the SHA256 of the browser it was built with (`browser/dist/` at build
time) and starts only that browser. When `lib/darkbot_browser_linux.AppImage` is missing or
another version, the bot opens a window that downloads the browser of its version from the
GitHub release, `<BROWSER_RELEASES_URL>/download/v<API_VERSION>/darkbot_browser_linux.AppImage`
(CMake cache variable, default `https://github.com/do-gamer/do_lib/releases`), and starts it
once the file is verified and in place. The window is written for every user: it says what
happens in plain words, shows the progress, and has two buttons:

- **Stop download**: stops it; the window then offers **Download again**.
- **Download in web browser instead**: opens the release page in the web browser with
  step-by-step instructions, and waits for the file in the user's Downloads folder
  (`xdg-user-dir DOWNLOAD` and `~/Downloads`): the right file is moved into `lib/` by itself.
  A file copied into `lib/` by hand works too.

GitHub limits downloads without an account (HTTP 429 or 403). The window says so then and offers
**Sign in to GitHub and download**: it opens GitHub's sign-in page, which leads to the file, with
step-by-step instructions. This is only for files on github.com.

A file with another SHA256 replaces nothing. The window is the class
`client/java/tanos/BrowserDownload.java`, compiled at build time and built into
`DarkTanos.so` (`cmake/embed_class.cmake`); it runs in the bot's JVM, in a class loader of
its own, and logs to the Tanos log (`[BrowserDownload] ...`). Without a display the browser
is downloaded without the window. `TANOS_BROWSER_URL` in the bot's environment downloads
the file from another URL instead (tests, mirrors); it is verified the same way.

This needs releases to keep their files: replacing the AppImage of a published release
breaks every `DarkTanos.so` of that version. A browser change gets a new version. A
`DarkTanos.so` you build yourself expects the browser of its own build (Electron builds are
not byte-identical), so copy that one into `lib/`; the download of a release would not
match it.

### Browser from your own URL

For a fork, or to keep the AppImage in another storage, give the full URL of the file to the
build:

```bash
./build.sh -b -d --browser-url https://example.com/v15/darkbot_browser_linux.AppImage
```

Then upload `browser/dist/darkbot_browser_linux.AppImage` of that build to this URL. It must be
a direct link to the file, not to a page. **Download in web browser instead** opens the same
link; the file is found in the Downloads folder if its name is `darkbot_browser_linux*.AppImage`.

Without `--browser-url` the browser comes from the GitHub release, as described above. The URL
isn't remembered: give it in every build. A fork that publishes its own GitHub releases the same
way (tag `v<API_VERSION>`) can change `BROWSER_RELEASES_URL` in `CMakeLists.txt` instead.
