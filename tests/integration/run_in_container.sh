#!/usr/bin/env bash
# Runs one integration scenario inside the container.
#   $1 = directory with DarkTanos.so, $2 = AppImage, $3 = label
set -u
LIBDIR="$1"; APPIMAGE="$2"; LABEL="$3"
SRC="$(cd "$(dirname "$0")" && pwd)"

# browser processes: the AppImage runtime and everything started from its mount/extraction dir
count_browser() {
    ps -eo args= | grep -cE '^(lib/darkbot_browser_linux\.AppImage|/tmp/(appimage_extracted_|\.mount_darkbo)[^ ]*)'
}
# a space in the install path must not break LD_PRELOAD
WORK="$(mktemp -d "/tmp/tanos it.XXXX")"
export HOME="$WORK/home"; mkdir -p "$HOME" "$WORK/lib" "$WORK/classes"

# the bot's layout: the JVM loads lib/DarkTanos.so, which is preloaded into the browser too
cp "$LIBDIR/DarkTanos.so" "$WORK/lib/"
LIB="$WORK/lib/DarkTanos.so"
cp "$APPIMAGE" "$WORK/lib/darkbot_browser_linux.AppImage"
if [[ -n "${TEST_SWF:-}" ]]; then
    cp "$TEST_SWF" "$WORK/test.swf" # e.g. the real game client
elif [[ -n "${MOUSE_TEST:-}" ]]; then
    python3 "$SRC/make_swf.py" "$WORK/test.swf" --report-input >/dev/null
else
    python3 "$SRC/make_swf.py" "$WORK/test.swf" >/dev/null
fi
python3 "$SRC/server.py" "$WORK" 8000 &
SERVER=$!

# XFT_DPI=192: HiDPI desktop ("Scale content down" in Cinnamon), the browser renders at scale 2
SCREEN=1600x1000
[[ -n "${XFT_DPI:-}" ]] && SCREEN=3200x2000
Xvfb :99 -screen 0 ${SCREEN}x24 -nolisten tcp >/dev/null 2>&1 &
XVFB=$!
export DISPLAY=:99
sleep 1
openbox >/dev/null 2>&1 &
WM=$!
sleep 1
# after the WM connected: Xvfb resets (dropping the resource) when its last client disconnects
[[ -n "${XFT_DPI:-}" ]] && echo "Xft.dpi: $XFT_DPI" | xrdb -merge

javac -d "$WORK/classes" "$SRC"/java/eu/darkbot/api/DarkTanos.java "$SRC"/java/TanosIT.java || exit 2

echo "### $LABEL${XFT_DPI:+ (Xft.dpi $XFT_DPI)}"
cd "$WORK"
shm_before=$(ipcs -m | grep -c '^0x')
sem_before=$(ipcs -s | grep -c '^0x')
TANOS_DEBUG=1 timeout ${TEST_TIMEOUT:-900} ${JAVA_PRELOAD:+env LD_PRELOAD=$JAVA_PRELOAD} java ${JAVA_OPTS:-} -Dtanos.lib="$LIB" -cp "$WORK/classes" TanosIT http://127.0.0.1:8000/ "$WORK/test.swf" ${SOAK_SECONDS:+--soak $SOAK_SECONDS}${STRESS_SECONDS:+--stress $STRESS_SECONDS}${CLICK_TEST:+--paste-test "$WORK/events.log"}${MOUSE_TEST:+--mouse-test "$WORK/events.log"}
status=$?
sleep 2

echo "RESULT leftover_browser_processes_after_jvm_exit $(count_browser)"
pkill -9 -f '^(lib/darkbot_browser_linux|/tmp/(appimage_extracted_|\.mount_darkbo))' 2>/dev/null; sleep 1

# bot killed with SIGKILL: no destructors run, the browser must notice and exit by itself
java -Dtanos.lib="$LIB" -cp "$WORK/classes" TanosIT http://127.0.0.1:8000/ "$WORK/test.swf" --launch-and-wait > "$WORK/launch.log" 2>&1 &
JPID=$!
for i in $(seq 1 90); do grep -q launch_only_valid_ms "$WORK/launch.log" && break; sleep 1; done
grep RESULT "$WORK/launch.log"
echo "RESULT browser_processes_while_running $(count_browser)"
kill -9 $JPID; sleep 5
echo "RESULT leftover_browser_processes_after_jvm_kill9 $(count_browser)"
echo "RESULT shm_segments_leaked $(( $(ipcs -m | grep -c '^0x') - shm_before ))"
echo "RESULT semaphores_leaked $(( $(ipcs -s | grep -c '^0x') - sem_before ))"
echo "--- lib log (filtered)"
echo "RESULT do_lib_hooks_installed $(grep -h 'Flash hooks installed' logs/*.log 2>/dev/null | wc -l)"
grep -hE "Plugin crashed|stopped after refresh|Uninstalling|\[\+\]|\[-\]|Flash hooks|\[fps\]|trampolines|\[debug\]|extract-and-run|restarting|Flash\] found|FlashIpc|BrowserScale|exited|killed by|Failed|failed|!" logs/*.log 2>/dev/null | sed -E 's/^\[[^]]+\] //' | sort | uniq -c | sort -rn | head -40

echo "--- browser log (filtered)"
grep -hE "\[browser\]" logs/*.log 2>/dev/null | grep -vE "IPC server listening|Socket closed" | sed -E 's/^\[[^]]+\] //' | sort | uniq -c | sort -rn | head -15
# the JVMs load do_lib's part too (one library): their exit logs an unload as well
echo "RESULT do_lib_unloads $(cat logs/*.log 2>/dev/null | grep -c 'do_lib unloading')"
echo "RESULT do_lib_uninstalls $(cat logs/*.log 2>/dev/null | grep -c 'Uninstalling')"
echo "RESULT leftover_extracted_dirs $(ls -d /tmp/appimage_extracted_* 2>/dev/null | wc -l)"

echo "--- browser download"
# A local "release" instead of GitHub (TANOS_BROWSER_URL): the browser of this build, and a
# file of another build (its SHA256 differs).
mkdir -p "$WORK/release"
cp "$APPIMAGE" "$WORK/release/darkbot_browser_linux.AppImage"
head -c 3000000 /dev/urandom > "$WORK/release/other_build.AppImage"
python3 -m http.server 8001 --bind 127.0.0.1 --directory "$WORK/release" >/dev/null 2>&1 &
RELEASE=$!
sleep 1
download_run() { # $1 = file of the release, $2 = output; runs the bot until killed
    TANOS_BROWSER_URL="http://127.0.0.1:8001/$1" java -Dtanos.lib="$LIB" -cp "$WORK/classes" TanosIT \
        http://127.0.0.1:8000/ "$WORK/test.swf" --launch-and-wait > "$2" 2>&1 &
    JPID=$!
}

# no browser in lib/: the window downloads it, checks its SHA256, and the bot starts it
rm -f "$WORK/lib/darkbot_browser_linux.AppImage"
download_run darkbot_browser_linux.AppImage "$WORK/download.log"
for i in $(seq 1 150); do grep -q launch_only_valid_ms "$WORK/download.log" && break; sleep 1; done
echo "RESULT download_launch_valid_ms $(sed -n 's/.*launch_only_valid_ms //p' "$WORK/download.log")"
echo "RESULT download_file_same $(cmp -s "$APPIMAGE" "$WORK/lib/darkbot_browser_linux.AppImage" && echo 1 || echo 0)"
echo "RESULT download_file_mode $(stat -c %a "$WORK/lib/darkbot_browser_linux.AppImage" 2>/dev/null)"
kill -9 $JPID; sleep 3
pkill -9 -f '^(lib/darkbot_browser_linux|/tmp/(appimage_extracted_|\.mount_darkbo))' 2>/dev/null; sleep 1

# lib/ has a browser of another build, and so has the release: nothing is replaced or started
cp "$WORK/release/other_build.AppImage" "$WORK/lib/darkbot_browser_linux.AppImage"
download_run other_build.AppImage "$WORK/download_other.log"
for i in $(seq 1 60); do grep -q 'download failed' logs/*.log 2>/dev/null && break; sleep 1; done
sleep 3
echo "RESULT download_other_build_refused $(grep -h 'is not the expected' logs/*.log 2>/dev/null | wc -l)"
echo "RESULT download_other_build_kept $(cmp -s "$WORK/release/other_build.AppImage" "$WORK/lib/darkbot_browser_linux.AppImage" && echo 1 || echo 0)"
echo "RESULT download_other_build_browser_processes $(count_browser)"
echo "RESULT download_part_files_left $(ls "$WORK"/lib/*.part 2>/dev/null | wc -l)"
kill -9 $JPID
grep -h "\[BrowserDownload\]\|\[Browser\] lib/" logs/*.log 2>/dev/null | sed -E 's/^\[[^]]+\] //'
kill $RELEASE 2>/dev/null

kill $WM $XVFB $SERVER 2>/dev/null
pkill -9 -f '^(lib/darkbot_browser_linux|/tmp/(appimage_extracted_|\.mount_darkbo))' 2>/dev/null
exit $status
