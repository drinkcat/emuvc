#!/usr/bin/env bash
# End-to-end libuvc tests against the emuvc libusb shim. See tests/libuvc/README.md.
# usage: scripts/libuvc-test.sh [-k PATTERN] [-v]
#   Tests upstream libuvc master, fetched into target/libuvc-src on every run.
#   LIBUVC_REPO / LIBUVC_REF select another repository or branch, tag or ref
#   (e.g. LIBUVC_REF=pull/336/head); LIBUVC_SRC=DIR tests a local checkout as is.
#   LIBUVC_TEST_MARKDOWN=FILE appends a Markdown report (e.g. $GITHUB_STEP_SUMMARY), titled
#   with LIBUVC_TEST_NAME if set. LIBUVC_TEST_RESULTS=FILE appends the results as tab-separated
#   records, for scripts/report-diff.py.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# LIBUVC_BUILD / LIBUVC_CMAKE_FLAGS select another libuvc build (e.g. with
# coverage instrumentation, see scripts/libuvc-coverage.sh). LIBUVC_TEST_CFLAGS are
# extra flags for the test programs, LIBUVC_PRELOAD libraries to load before the shim
# (both used by scripts/libuvc-asan.sh).
BUILD="${LIBUVC_BUILD:-$ROOT/target/libuvc-build}"
OUT="$BUILD/tests"
SHIM="$ROOT/target/debug/libemuvc_libusb.so"
# macOS: programs bind libusb's functions to libusb-1.0.0.dylib by name, so no preloading.
# dyld looks for that file name in DYLD_LIBRARY_PATH first: a directory holding the shim under it.
# macOS drops DYLD_* variables for its protected programs (/bin/sh...): `env` sets it last, see run_case.
MACOS=0
case "$(uname -s)" in Darwin) MACOS=1; SHIM="$ROOT/target/debug/libemuvc_libusb.dylib" ;; esac
# GNU timeout: Homebrew's coreutils names it gtimeout.
TIMEOUT="timeout"
command -v timeout >/dev/null || TIMEOUT=gtimeout
# Windows (MSYS2, MinGW): no LD_PRELOAD and no rpath. Programs load the DLLs next to them first, so
# libuvc's DLL goes there, and the shim as libusb-1.0.dll.
WINDOWS=0
case "$(uname -s)" in MINGW*|MSYS*|CYGWIN*) WINDOWS=1; SHIM="$ROOT/target/debug/emuvc_libusb.dll" ;; esac
CFG="$ROOT/tests/libuvc/configs"
# For EMUVC_DEVICE=lsusb:FILE. MSYS2 turns a variable that is a path (EMUVC_CONFIG) into a Windows one for
# Windows programs, but not a path after "lsusb:".
LSUSB="$ROOT/tests/fixtures/lsusb"
if [ $WINDOWS = 1 ]; then LSUSB="$(cygpath -m "$LSUSB")"; fi
PATTERN=""
VERBOSE=0

while getopts "k:vh" o; do
  case $o in
    k) PATTERN=$OPTARG ;;
    v) VERBOSE=1 ;;
    *) echo "usage: $0 [-k PATTERN] [-v]" >&2; exit 2 ;;
  esac
done

# ---- libuvc source ----
if [ -n "${LIBUVC_SRC:-}" ]; then
  LIBUVC_DESC="local tree $LIBUVC_SRC"
  LIBUVC_COMMIT="not a git checkout"; LIBUVC_SHA=""
  if [ -e "$LIBUVC_SRC/.git" ]; then
    LIBUVC_COMMIT="$(git -C "$LIBUVC_SRC" log -1 --format='%h %s')"
    LIBUVC_SHA="$(git -C "$LIBUVC_SRC" rev-parse HEAD)"
  fi
else
  LIBUVC_SRC="$ROOT/target/libuvc-src"
  LIBUVC_REPO="${LIBUVC_REPO:-https://github.com/libuvc/libuvc}"
  LIBUVC_REF="${LIBUVC_REF:-master}"
  LIBUVC_DESC="$LIBUVC_REPO $LIBUVC_REF"
  # Always name the clone's repository: with a damaged target/libuvc-src/.git, `git -C`
  # would fall back to the enclosing emuvc repository and check libuvc out over it.
  lgit() { git --git-dir="$LIBUVC_SRC/.git" --work-tree="$LIBUVC_SRC" "$@"; }
  lgit rev-parse --git-dir >/dev/null 2>&1 || { rm -rf "$LIBUVC_SRC"; git init -q "$LIBUVC_SRC"; }
  if lgit fetch -q --depth 1 "$LIBUVC_REPO" "$LIBUVC_REF"; then
    lgit checkout -q --force --detach FETCH_HEAD
  elif lgit rev-parse -q --verify HEAD >/dev/null; then
    echo "warning: cannot fetch $LIBUVC_DESC, testing the libuvc fetched last" >&2
    LIBUVC_DESC="$LIBUVC_DESC (fetch failed, older copy)"
  else
    echo "cannot fetch $LIBUVC_DESC" >&2; exit 2
  fi
  LIBUVC_COMMIT="$(lgit log -1 --format='%h %s')"
  LIBUVC_SHA="$(lgit rev-parse HEAD)"
fi
LIBUVC_SRC="$(cd "$LIBUVC_SRC" && pwd)"
echo "libuvc: $LIBUVC_DESC at $LIBUVC_COMMIT"

# ---- build ----
# A build directory belongs to one source tree: start over when the source changes.
if [ -f "$BUILD/CMakeCache.txt" ] && ! grep -qxF "CMAKE_HOME_DIRECTORY:INTERNAL=$LIBUVC_SRC" "$BUILD/CMakeCache.txt"; then
  case $BUILD in
    "$ROOT"/target/*) rm -rf "$BUILD" ;;
    *) echo "$BUILD was configured for another libuvc source tree" >&2; exit 2 ;;
  esac
fi
(cd "$ROOT" && cargo build -q -p emuvc-libusb)
# shellcheck disable=SC2086
cmake -S "$LIBUVC_SRC" -B "$BUILD" -DCMAKE_BUILD_TYPE=Debug ${LIBUVC_CMAKE_FLAGS:-} >"$ROOT/target/libuvc-build.log" 2>&1
cmake --build "$BUILD" -j"$(getconf _NPROCESSORS_ONLN)" >>"$ROOT/target/libuvc-build.log" 2>&1 \
  || { tail -20 "$ROOT/target/libuvc-build.log"; exit 2; }
mkdir -p "$OUT"
RPATH=("-Wl,-rpath,$BUILD")
PRELOAD=(LD_PRELOAD="${LIBUVC_PRELOAD:+$LIBUVC_PRELOAD:}$SHIM")
WEAK=()
if [ $MACOS = 1 ]; then
  mkdir -p "$OUT/emuvc-shim"
  ln -sf "$SHIM" "$OUT/emuvc-shim/libusb-1.0.0.dylib"
  PRELOAD=(DYLD_LIBRARY_PATH="$OUT/emuvc-shim")
  # api_test's optional libuvc functions (its __attribute__((weak)) declarations): may be missing
  # from libuvc, resolved at run time. macOS's linker wants each one named.
  WEAK=("-Wl,-U,_uvc_get_power_mode_bitmap" "-Wl,-U,_uvc_get_control_interface" "-Wl,-U,_uvc_get_stream_ctrl_frame_desc")
elif [ $WINDOWS = 1 ]; then
  RPATH=()
  PRELOAD=()
  cp "$BUILD"/libuvc*.dll "$OUT/"
  cp "$SHIM" "$OUT/libusb-1.0.dll"
fi
# shellcheck disable=SC2046,SC2086
cc -g -O1 -Wall -Wextra ${LIBUVC_TEST_CFLAGS:-} -o "$OUT/stream_test" "$ROOT/tests/libuvc/stream_test.c" \
  -I"$LIBUVC_SRC/include" -I"$BUILD/include" -L"$BUILD" -luvc ${RPATH[@]+"${RPATH[@]}"} \
  $(pkg-config --cflags --libs libjpeg libusb-1.0) -lpthread
# api_test uses libuvc internals (libuvc_internal.h) and libusb directly
# shellcheck disable=SC2046,SC2086
cc -g -O1 -Wall -Wextra ${LIBUVC_TEST_CFLAGS:-} -o "$OUT/api_test" "$ROOT/tests/libuvc/api_test.c" \
  -I"$LIBUVC_SRC/include" -I"$BUILD/include" -L"$BUILD" -luvc ${RPATH[@]+"${RPATH[@]}"} \
  $(pkg-config --cflags --libs libjpeg libusb-1.0) -lpthread ${WEAK[@]+"${WEAK[@]}"}

# ---- runner ----
# Exit status: 1 failed check, 2 setup error, 3 api_test watchdog (hang), 86 sanitizer error
# (scripts/libuvc-asan.sh), 124 timeout, 128+N signal N.
status() {
  case $1 in
    3) echo "3 (hang, watchdog)" ;; 86) echo "86 (sanitizer)" ;; 124) echo "124 (timeout)" ;; 134) echo "134 (SIGABRT)" ;;
    136) echo "136 (SIGFPE)" ;; 139) echo "139 (SIGSEGV)" ;; *) echo "$1" ;;
  esac
}
# LIBUVC_TEST_RESULTS records, tab-separated (read by scripts/report-diff.py):
#   suite NAME | libuvc REPO SHA DESCRIPTION | case NAME VERDICT EXIT-STATUS
# and from scripts/gcov-summary.py --results: coverage FILE METRIC COVERED TOTAL
result() { [ -z "${LIBUVC_TEST_RESULTS:-}" ] || { local IFS=$'\t'; echo "$*" >> "$LIBUVC_TEST_RESULTS"; }; }
result suite "${LIBUVC_TEST_NAME:-}"
result libuvc "${LIBUVC_REPO:-}" "$LIBUVC_SHA" "$LIBUVC_DESC at $LIBUVC_COMMIT"
PASS=0; FAIL=0; XFAIL=0
FAILED=() # "name rc" of failed cases
BUGS=(); FIXED=() # "name|reference" of known libuvc bugs: still failing / passing now
# Not $TMP: MSYS2 exports it, and Windows programs would take this file for their temporary directory.
CASE_OUT="$(mktemp)"; trap 'rm -f "$CASE_OUT"' EXIT

# run_case NAME EXPECT [VAR=val ...] -- stream_test args...
#   EXPECT: pass   must exit 0 (EXPECT_RC=N: exit N, an expected, checked failure) and print a line
#                  matching CHECK_RE (grep -E on the output) if set, and none matching CHECK_NOT_RE.
#           robust a misbehaving device or an injected fault: failing cleanly (exit 1) is as good as
#                  working. Crashes, hangs, sanitizer reports and setup errors fail. CHECK_RE applies.
#           bug    a known libuvc bug, BUG="reference: what is wrong". The case checks the correct
#                  behaviour like a pass case. Failing cleanly is XFAIL (still broken, the suite
#                  passes); passing is XPASS (fixed upstream: make it a pass case). Crashes, hangs
#                  and sanitizer reports fail, unless BUG_CRASH=1 (the bug is the crash).
run_case() {
  local name=$1 expect=$2; shift 2
  local envs=()
  while [ "$1" != "--" ]; do envs+=("$1"); shift; done
  shift
  [[ -n "$PATTERN" && ! "$name" =~ $PATTERN ]] && return 0
  local t0=$SECONDS rc=0
  # Emulator-side frame stats ("stop streaming ... frames_dropped") help tell
  # device drops from host drops when a case fails.
  # timeout stays outside LD_PRELOAD: only the test process gets the shim (and libasan).
  $TIMEOUT -k 10 60 env ${PRELOAD[@]+"${PRELOAD[@]}"} EMUVC_LOG="${EMUVC_LOG:-emuvc_uvc::stream=info}" "${envs[@]}" "$OUT/${TEST_BIN:-stream_test}" "$@" >"$CASE_OUT" 2>&1 || rc=$?
  local secs=$((SECONDS - t0)) rc_ok=0 re_ok=1 clean=0 verdict=FAIL
  # macOS: no core dumps on a runner. A crash (a signal but SIGTERM/SIGKILL, so no timeout) runs again
  # under lldb, for a backtrace in the case's output: every thread's, then the crashed thread's top
  # frames again, last, where a failure's output (its last lines) shows them. SIGALRM passes through.
  if [ $MACOS = 1 ] && [ $rc -gt 128 ] && [ $rc -lt 160 ] && [ $rc != 137 ] && [ $rc != 143 ] && command -v lldb >/dev/null; then
    { echo "--- lldb, the case again:"
      $TIMEOUT -k 10 120 env EMUVC_LOG=warn "${envs[@]}" lldb --batch \
        -o "settings set target.env-vars ${PRELOAD[*]}" -o "process handle SIGALRM -s false -p true" \
        -o run -k "thread backtrace all" -k "thread backtrace 12" -k quit -- "$OUT/${TEST_BIN:-stream_test}" "$@" 2>&1 | tail -n 200 || true
    } >>"$CASE_OUT"
  fi
  [ $rc -eq "${EXPECT_RC:-0}" ] && rc_ok=1
  if [ -n "${CHECK_RE:-}" ] && ! grep -Eq "$CHECK_RE" "$CASE_OUT"; then re_ok=0; echo "(missing output /$CHECK_RE/)" >>"$CASE_OUT"; fi
  if [ -n "${CHECK_NOT_RE:-}" ] && grep -Eq "$CHECK_NOT_RE" "$CASE_OUT"; then re_ok=0; echo "(unexpected output /$CHECK_NOT_RE/)" >>"$CASE_OUT"; fi
  case $rc in 0|1) clean=1 ;; esac
  case $expect in
    pass) [ $rc_ok$re_ok = 11 ] && verdict=PASS ;;
    robust) [ $clean$re_ok = 11 ] && verdict=PASS ;;
    bug)
      if [ $rc_ok$re_ok = 11 ]; then verdict=XPASS
      elif [ $clean = 1 ] || [ -n "${BUG_CRASH:-}" ]; then verdict=XFAIL; fi ;;
    *) echo "run_case $name: bad EXPECT $expect" >&2; exit 2 ;;
  esac
  result case "$name" $verdict "$(status $rc)"
  local summary; summary=$({ grep -E '^RESULT|^devices:' "$CASE_OUT" || true; } | tr '\n' ' ')
  case $verdict in
    PASS) PASS=$((PASS + 1)); echo "PASS $name (${secs}s) $summary" ;;
    XPASS) PASS=$((PASS + 1)); FIXED+=("$name|$BUG"); echo "XPASS $name (${secs}s) [fixed? $BUG] $summary" ;;
    XFAIL) XFAIL=$((XFAIL + 1)); BUGS+=("$name|$BUG"); echo "XFAIL $name rc=$rc (${secs}s) [$BUG]" ;;
    FAIL) FAIL=$((FAIL + 1)); FAILED+=("$name $rc"); echo "FAIL $name rc=$rc (${secs}s) $summary" ;;
  esac
  # GitHub Actions annotations: shown on the run and the pull request's checks.
  if [ "${GITHUB_ACTIONS:-}" = true ]; then
    local suite="libuvc suite${LIBUVC_TEST_NAME:+ ($LIBUVC_TEST_NAME)}"
    case $verdict in
      XPASS) echo "::warning title=XPASS in $suite::$name passes now, libuvc fixed? ($BUG) Make it a pass case." ;;
      FAIL) echo "::error title=FAIL in $suite::$name: exit status $rc" ;;
    esac
  fi
  if [ $VERBOSE = 1 ]; then sed 's/^/    | /' "$CASE_OUT"
  elif [ $verdict = FAIL ]; then
    # The failed checks first (api_test's "FAIL [mode] ..."), which the last lines may not show.
    { { grep -E '^ *FAIL \[' "$CASE_OUT" || true; } | head -10; tail -15 "$CASE_OUT"; } | sed 's/^/    | /'
  elif [ $verdict = XFAIL ]; then { grep -E '^ *FAIL|^uvc_' "$CASE_OUT" || true; } | head -3 | sed 's/^/    | /'; fi
  CHECK_RE=""; CHECK_NOT_RE=""; EXPECT_RC=""; BUG=""; BUG_CRASH=""; return 0
}
CHECK_RE=""; CHECK_NOT_RE=""; EXPECT_RC=""; BUG=""; BUG_CRASH=""

D=EMUVC_DEVICE=luxvisions-30c9-0052
V=EMUVC_CLOCK=virtual

# On the real-time clock, the camera skips a frame when the host hasn't taken the previous one in time (an
# event thread stalled for a frame interval, 33 ms, as on loaded CI runners under ASan): a couple of gaps are
# host scheduling. The rate must hold. On the virtual clock the camera waits for the host: no frame may be lost.
# The macOS and Windows runners are slower: there the 1080p MJPEG frames come at 21-24 fps with 9-21 skipped
# and up to 4 gaps (CI, Dec 2026), so they get more slack. mjpeg-1080p-virtual still checks every frame.
MJPEG_1080P_SLACK=(--fps-tol 10 --max-gaps 2)
if [ "$MACOS" = 1 ] || [ "$WINDOWS" = 1 ]; then MJPEG_1080P_SLACK=(--fps-tol 35 --max-gaps 10); fi
run_case mjpeg-1080p pass $D -- -f mjpeg -s 1920x1080 -r 30 -n 60 -t 15 "${MJPEG_1080P_SLACK[@]}"
run_case mjpeg-1080p-virtual pass $D $V -- -f mjpeg -s 1920x1080 -r 30 -n 60 -t 15
run_case yuyv-vga pass $D -- -f yuyv -s 640x480 -r 30 -n 60 -t 15
run_case yuyv-1080p pass $D -- -f yuyv -s 1920x1080 -r 5 -n 10 -t 20
run_case virtual-clock pass $D $V -- -f mjpeg -s 640x480 -r 30 -n 300 -t 9
# A consumer slower than the frame rate: libuvc overwrites frames its callback thread has not taken
# yet. Those must count as skipped, not as gaps (which stay at 0 allowed).
CHECK_RE='skipped=[1-9]' run_case slow-callback pass $D -- -f mjpeg -s 640x480 -r 30 -n 20 -t 15 --cb-sleep 70
run_case controls pass $D -- --controls
# Two Luxvisions cameras: 2 entries, or 4 when libuvc lists each video function (RGB and IR, libuvc#375).
CHECK_RE='devices: [24]$' run_case two-devices pass EMUVC_DEVICE=luxvisions-30c9-0052,luxvisions-30c9-0052 -- --list
# Logitech C930e (046d:0843): libuvc only parses configuration index 0, the UVC 1.0 one here; the
# UVC 1.5 configuration (encoding unit, H.264) must not get in the way.
C930E=EMUVC_DEVICE=logitech-046d-0843
run_case c930e-mjpeg pass $C930E -- -f mjpeg -s 1280x720 -r 30 -n 30 -t 15
run_case c930e-yuyv pass $C930E -- -f yuyv -s 640x480 -r 30 -n 30 -t 15
# The C930e with its UVC 1.5 configuration active (as after `echo 2 > bConfigurationValue`): libuvc
# must parse that one, not configuration index 0. The first case checks the emulation.
CHECK_RE='open=0 .* config=2 ' TEST_BIN=api_test run_case api-c930e-config-2-active pass EMUVC_CONFIG="$CFG/c930e-config-2.toml" $V -- open
BUG="libuvc#357: libuvc parses configuration index 0 (UVC 1.0 here), not the active configuration (UVC 1.5)" \
  CHECK_RE='open=0 .* config=2 bcduvc=0x0150' TEST_BIN=api_test run_case api-c930e-config-2 bug EMUVC_CONFIG="$CFG/c930e-config-2.toml" $V -- open
run_case iso-errors pass EMUVC_CONFIG="$CFG/iso-errors.toml" -- -f mjpeg -s 640x480 -r 30 -n 60 -t 20 --allow-gaps --allow-corrupt
# The device commits dwMaxPayloadTransferSize 0: libuvc must not crash (it divided by zero before
# libuvc#340) and falls back to the first alt setting with bandwidth. That alt is too small for the
# stream, so frames arrive with gaps; only check that it streams.
CHECK_RE='start streaming .* 192 bytes/payload' run_case zero-max-payload pass EMUVC_CONFIG="$CFG/zero-max-payload.toml" -- -f yuyv -s 640x480 -r 30 -n 10 -t 20 --allow-gaps
run_case no-eof pass EMUVC_CONFIG="$CFG/no-eof.toml" -- -f yuyv -s 640x480 -r 30 -n 30 -t 15
# Payload header timestamps (StreamQuirks::clock): the header shrinks mid-frame / the clock misbehaves.
run_case pts-first-only pass EMUVC_CONFIG="$CFG/pts-first-only.toml" -- -f yuyv -s 640x480 -r 30 -n 30 -t 15
run_case pts-first-only-mjpeg pass EMUVC_CONFIG="$CFG/pts-first-only.toml" -- -f mjpeg -s 1280x720 -r 30 -n 30 -t 15
run_case clock-wrap-jitter pass EMUVC_CONFIG="$CFG/clock-wrap-jitter.toml" -- -f mjpeg -s 1280x720 -r 30 -n 60 -t 15
# 243 bytes of metadata in every payload header: frames intact, metadata bounded, and each frame's own
# (--check-meta: it starts with the frame index).
CHECK_RE='meta=[1-9]' run_case header-255 pass EMUVC_CONFIG="$CFG/header-255.toml" -- -f yuyv -s 640x480 -r 30 -n 30 -t 15 --check-meta
# Metadata on every other frame only: a frame without must not report the previous frame's.
BUG="a frame without payload header metadata reports the previous frame's: _uvc_populate_frame() updates frame->metadata only when the frame has some" \
  CHECK_RE='meta=[1-9]' run_case header-metadata-every-other bug EMUVC_CONFIG="$CFG/header-metadata-every-other.toml" -- -f yuyv -s 640x480 -r 30 -n 30 -t 15 --check-meta
# EOF in a header-only payload after each frame's data (the FID still toggles): frames intact.
run_case eof-payload pass EMUVC_CONFIG="$CFG/eof-payload.toml" -- -f yuyv -s 640x480 -r 30 -n 30 -t 15
BUG="EOF in a header-only payload is ignored (checked only when the payload has data): without an FID toggle, MJPEG frames never end" \
  run_case eof-payload-no-fid bug EMUVC_CONFIG="$CFG/eof-payload-no-fid.toml" -- -f mjpeg -s 640x480 -r 30 -n 30 -t 15
# ERR on one payload in the middle of every 3rd frame: those frames may be dropped, not delivered with a hole.
BUG="ERR on one payload: libuvc drops that payload only, and delivers the frame with a hole" \
  run_case err-payload bug EMUVC_CONFIG="$CFG/err-payload.toml" -- -f yuyv -s 640x480 -r 30 -n 30 -t 20 --allow-gaps
# Frames longer than their size (libuvc#183, #184, #209): dropping them is allowed, bogus frames are not.
BUG="frames longer than dwMaxVideoFrameSize: libuvc publishes the full buffer, then delivers the bytes past it, from the payloads after, as a frame of their own" \
  run_case frame-overrun bug EMUVC_CONFIG="$CFG/frame-overrun.toml" -- -f yuyv -s 640x480 -r 30 -n 30 -t 20 --allow-gaps
# The built-in iSight's packet format (a tagged header packet per frame, then headerless data).
run_case isight pass EMUVC_CONFIG="$CFG/isight.toml" -- -f yuyv -s 640x480 -r 30 -n 30 -t 15
# libuvc #270: SuperSpeed isochronous alternate settings carry bursts (wBytesPerInterval above 1024):
# libuvc must size them from the endpoint companion descriptor and pick the 4096-byte one.
CHECK_RE='start streaming .* 4096 bytes/payload' run_case ss-burst pass EMUVC_CONFIG="$CFG/synthetic-iso-ss.toml" -- -f yuyv -s 640x480 -r 30 -n 30 -t 15
# The same, with the method 3 still endpoint before the video endpoint in each alternate setting: the
# still endpoint's companion (wBytesPerInterval 0) must not be taken for the video endpoint's.
BUG="libuvc PR #381: uvc_stream_start() sizes packets from the first endpoint with a SuperSpeed companion, the still endpoint here: no altsetting has bandwidth" \
  CHECK_RE='start streaming .* 4096 bytes/payload' run_case ss-still-endpoint-first bug EMUVC_CONFIG="$CFG/ss-still-endpoint-first.toml" -- \
  -f yuyv -s 640x480 -r 30 -n 30 -t 15
# Interfaces numbered from 2 (VideoControl 2, VideoStreaming 3): libuvc must use numbers, not positions,
# to find, claim and address them (libuvc#381). The stream, then every control (wIndex holds the VC
# interface number).
run_case interface-numbers-offset pass EMUVC_CONFIG="$CFG/interface-numbers-offset.toml" -- -f yuyv -s 640x480 -r 30 -n 30 -t 15
CHECK_RE='^RESULT mode=still ' TEST_BIN=api_test run_case api-interface-numbers-offset pass EMUVC_CONFIG="$CFG/interface-numbers-offset.toml" -- info controls still
# usbfs's memory limit (the shim's usbfs_memory_mb, 16 MiB by default as on Linux): a submit past it fails with
# ENOMEM. libuvc submits 100 transfers per stream, and when one fails, it streams on the ones before. Down to
# 1 MiB, as when other usbfs users hold the rest (libuvc#204): 10 of its isochronous transfers fit (I/O
# error for the 11th), 31 of its bulk ones (NO_MEM). Every frame must arrive.
USBFS_LOG=EMUVC_LOG=emuvc_libusb=warn,emuvc_uvc::stream=info
CHECK_RE='usbfs: 98304-byte URB refused' run_case usbfs-memory-1mb pass $USBFS_LOG EMUVC_CONFIG="$CFG/usbfs-memory-1mb.toml" -- \
  -f yuyv -s 640x480 -r 30 -n 60 -t 15
# Not on macOS: libuvc submits 20 transfers there (LIBUVC_NUM_TRANSFER_BUFS), and 20 bulk ones fit.
[ $MACOS = 1 ] || CHECK_RE='usbfs: 32768-byte URB refused' run_case usbfs-memory-1mb-bulk pass $USBFS_LOG EMUVC_CONFIG="$CFG/usbfs-memory-1mb-bulk.toml" -- \
  -f yuyv -s 640x480 -r 30 -n 60 -t 15
# Some Android kernels refuse every URB past a size (libuvc#326, #299: "submiturb failed, errno=12"), here
# libuvc's 96 KiB isochronous transfers. No transfer can be submitted: uvc_start_streaming() must fail, with
# the I/O error libusb reports (LIBUVC_PACKETS_PER_TRANSFER_MAX, libuvc#327, is the build-time workaround).
EXPECT_RC=1 CHECK_RE='^uvc_start_streaming: I/O error' run_case usbfs-urb-limit pass EMUVC_CONFIG="$CFG/usbfs-urb-limit.toml" -- \
  -f yuyv -s 640x480 -r 30 -n 30 -t 10
# GET_DEF(brightness) stalls: libuvc must report PIPE for it (a failed check, so stream_test exits 1).
EXPECT_RC=1 CHECK_RE='FAIL brightness GET_DEF = .*\(Pipe\)' run_case stall-get-def pass EMUVC_CONFIG="$CFG/stall-get-def.toml" -- --controls

# api_test: public API coverage (see tests/libuvc/api_test.c); modes adapt to the device.
# run_api NAME [VAR=val ...] -- api_test args...  (failure = crash/hang/inconsistent data)
run_api() { local name=$1; shift; TEST_BIN=api_test run_case "$name" pass "$@"; }
for m in info controls convert poll still multi status async negotiate; do
  CHECK_RE="^RESULT mode=$m " run_api "api-$m" $D -- -m 500 "$m"
done
CHECK_RE='^RESULT mode=info ' run_api api-info-two-devices EMUVC_DEVICE=luxvisions-30c9-0052,luxvisions-30c9-0052 -- info
CHECK_RE='^RESULT mode=wrap ' run_api api-c930e $C930E $V -- -m 1500 all
CHECK_RE='^RESULT mode=poll ' run_api api-poll-virtual-clock $D $V -- poll
# Automatic modes (AE, AF, AWB, auto hue) that move their controls every 100 ms (auto-drift.toml), each change
# reported with a Control Change interrupt (autoupdate): libuvc must hand them all to the status callback,
# with the control's value, and none once the mode is off.
CHECK_RE='^RESULT mode=autoupdate ' run_api api-autoupdate EMUVC_CONFIG="$CFG/auto-drift.toml" -- autoupdate
# libuvc #267: polling uvc_stream_get_frame() at 260 fps, in real time, must not time out.
CHECK_RE='^RESULT mode=poll ' run_api api-issue-267-elp-260fps EMUVC_CONFIG="$CFG/issue-267-elp-260fps.toml" -- poll
CHECK_RE='^RESULT mode=poll ' run_api api-poll-no-eof EMUVC_CONFIG="$CFG/no-eof.toml" -- poll
CHECK_RE='^RESULT mode=convert ' run_api api-convert-no-dht EMUVC_CONFIG="$CFG/no-dht.toml" -- convert

# Quirky-but-working devices: the API must behave as on the default device (strict).
for c in header-6 header-long header-255 eof-payload probe-extra-fields isight idle-zlp probe-len-26 probe-no-frame-size startup-delay no-fid-toggle pts-first-only \
         clock-wrap-jitter probe-clock-frequency; do
  CHECK_RE='^RESULT mode=poll ' run_api "api-poll-$c" EMUVC_CONFIG="$CFG/$c.toml" -- poll negotiate
done
# Misbehaving devices: -l counts failed expectations as soft; crashes and hangs still fail.
for c in err-bit drop-truncate header-2 header-lie header-lie-scr header-len-0 header-len-1 mjpeg-no-eof-no-fid \
         probe-len-34-strict ignore-format iso-faults disconnect bogus-header bulk-faults probe-small-frame-size \
         probe-bogus-frame probe-no-frame-size-h264 empty-frames mjpeg-no-soi; do
  CHECK_RE='^RESULT mode=negotiate ' run_api "api-fault-$c" EMUVC_CONFIG="$CFG/$c.toml" -- -l poll still status negotiate
done

# Synthetic devices (every control/unit/format, bulk/SuperSpeed/UVC 1.0/two streams/...): all modes, strict.
for c in "$CFG"/synthetic-*.toml; do
  n=$(basename "$c" .toml)
  CHECK_RE='^RESULT mode=wrap ' run_api "api-$n" EMUVC_CONFIG="$c" $V -- -m 1500 all
done

# Malformed descriptors (configs/desc-*.toml, emuvc_devices::patch) the host must cope with: all modes, strict.
for c in desc-unknown-vs-subtype desc-color-before-frames desc-num-frames-over desc-duplicate-frame desc-vc-vendor-descriptor \
         desc-bcduvc-010a desc-unknown-guid desc-still-compression desc-format-no-frames desc-no-camera-terminal; do
  CHECK_RE='^RESULT mode=wrap ' run_api "api-$c" EMUVC_CONFIG="$CFG/$c.toml" $V -- -m 1500 all
done

# Descriptor validation (configs/desc-validation.toml, one camera per broken length/count/order, by PID):
# libuvc must reject each with UVC_ERROR_INVALID_DEVICE (-50), without crashing or reading past it.
while read -r pid name; do
  CHECK_RE='open=-50 ' TEST_BIN=api_test run_case "desc-$name" pass EMUVC_CONFIG="$CFG/desc-validation.toml" $V -- -d "1209:$pid" open
done <<'EOF'
0101 vc-header-short
0102 input-terminal-short
0103 input-terminal-controls-over
0104 processing-unit-controls-over
0105 selector-unit-short
0106 extension-unit-short
0107 extension-unit-pins-over
0108 extension-unit-controls-over
0109 vc-descriptor-tiny
010a vc-interface-number-over
010b vs-input-header-short
010c uncompressed-format-short
010d mjpeg-format-short
010e frame-based-format-short
010f mjpeg-frame-short
0110 mjpeg-frame-continuous-short
0111 frame-based-frame-short
0112 frame-based-frame-continuous-short
0113 frame-based-frame-intervals-over
0114 frame-before-format
0115 frame-based-frame-before-format
0116 still-before-format
0117 still-short
0118 still-sizes-over
0119 still-compression-over
EOF
# UVC cameras with vendor-specific interface classes (bInterfaceClass 0xff): The Imaging Source's,
# which libuvc recognises by VID/PID (all modes, strict), and Logitech's, which uvcvideo binds by
# VID/PID and libuvc doesn't list.
CHECK_RE='^RESULT mode=wrap ' run_api api-tis-vendor-class EMUVC_CONFIG="$CFG/tis-vendor-class.toml" $V -- -m 1500 all
BUG="UVC cameras with vendor-specific interface classes (QuickCam 046d:08c1-08c7, Aveo 1871:0516, Oculus 2833:0211), which uvcvideo binds by VID/PID: libuvc only knows The Imaging Source's" \
  CHECK_RE='open=0 ' TEST_BIN=api_test run_case api-quickcam-vendor-class bug EMUVC_CONFIG="$CFG/quickcam-vendor-class.toml" $V -- open
# A camera with two video functions (Luxvisions: RGB and IR, each a VideoControl interface with its
# streaming interface, like the two cameras of stereo devices). uvcvideo makes a video device of each;
# libuvc lists the camera once and only ever uses its first function.
BUG="libuvc uses a camera's first video function only: the Luxvisions IR function and the second camera of stereo devices (libuvc#170, #265, #241, #302) are out of reach" \
  CHECK_RE='devices=2 ' TEST_BIN=api_test run_case api-second-function bug $D $V -- open
# Both functions of a stereo camera open and streaming at once, each from its own interfaces: the camera of
# libuvc#302 from the reporter's lsusb -v (0001:c002, a Linux UVC gadget: two UVC 1.1 functions "l1" and
# "r2", without status endpoints, then an ADB interface). Its reporter ran a libuvc client per camera: both
# opened the first function, the second got Busy. (Not the Luxvisions: libuvc can't stream its IR format.)
BUG="libuvc#302: the second camera of a stereo camera is out of reach (libuvc uses the first video function only)" \
  CHECK_RE='^RESULT mode=stereo ' TEST_BIN=api_test run_case api-issue-302-stereo bug \
  EMUVC_DEVICE="lsusb:$LSUSB/issues/302-0001_c002.txt" $V -- -d 0001:c002 stereo
# A VC header that lists no streaming interface (libuvc#172, #195, #71): the camera must still open (its
# controls work); see api-desc-vc-no-streaming/* below for the other modes.
CHECK_RE='open=0 ' TEST_BIN=api_test run_case api-desc-vc-no-streaming pass EMUVC_CONFIG="$CFG/desc-vc-no-streaming.toml" $V -- open
# libuvc skips 199e:8201-8208 (The Imaging Source) when listing devices.
CHECK_RE='devices=0 ' run_api api-skip-199e-8201 EMUVC_CONFIG="$CFG/skip-199e-8201.toml" $V -- open
# An 8-byte input terminal (composite connector), valid: the camera must open (libuvc#380).
CHECK_RE='open=0 ' TEST_BIN=api_test run_case api-desc-composite-input pass EMUVC_CONFIG="$CFG/desc-composite-input.toml" $V -- open
# Valid descriptors libuvc rejects (uvcvideo takes them): the camera must open.
BUG="bcdUVC 0x0101: uvc_open fails with UVC_ERROR_NOT_SUPPORTED" \
  CHECK_RE='open=0 ' TEST_BIN=api_test run_case api-desc-bcduvc-0101 bug EMUVC_CONFIG="$CFG/desc-bcduvc-0101.toml" $V -- open
# The class-specific VS descriptors after the bulk endpoint (Ecamm Pico iMage): libusb hands them over as
# the endpoint's extra bytes, where uvcvideo looks too, and libuvc since libuvc#371. libuvc must stream.
CHECK_RE='^RESULT mode=poll ' TEST_BIN=api_test run_case api-desc-cs-after-endpoint pass EMUVC_CONFIG="$CFG/desc-cs-after-endpoint.toml" $V -- poll
# The same layout on a real camera, from its lsusb -v dump (libuvc#371): the uvlook mini (13d3:784b,
# UVC 1.0, bulk), whose MJPEG and YUYV formats libuvc must find and stream.
CHECK_RE='^RESULT mode=poll ' TEST_BIN=api_test run_case api-uvlook-mini pass \
  EMUVC_DEVICE="lsusb:$LSUSB/issues/371-13d3_784b.txt" $V -- -d 13d3:784b info poll
# The same layout on SuperSpeed: libusb hands over the endpoint's SuperSpeed companion first, then the VS
# descriptors. libuvc reads the companion's bMaxBurst as a VS subtype. 15, what SuperSpeed bulk cameras use,
# is no subtype and is skipped: libuvc must stream. 7 is parsed as a 6-byte VS_FRAME_MJPEG descriptor and
# rejected, so the camera doesn't open. uvcvideo refuses both (the VM test): it looks for the VS descriptors
# after the endpoint only when the first descriptor there is a CS_INTERFACE one.
CHECK_RE='^RESULT mode=poll ' TEST_BIN=api_test run_case api-desc-cs-after-endpoint-ss pass EMUVC_CONFIG="$CFG/desc-cs-after-endpoint-ss.toml" $V -- poll
BUG="class-specific VS descriptors after a SuperSpeed endpoint and its companion, bMaxBurst 7: uvc_parse_vs() doesn't check bDescriptorType, parses the companion as a VS_FRAME_MJPEG descriptor and rejects it, and uvc_open() fails" \
  CHECK_RE='^RESULT mode=poll ' TEST_BIN=api_test run_case api-desc-cs-after-endpoint-ss-burst7 bug EMUVC_CONFIG="$CFG/desc-cs-after-endpoint-ss-burst7.toml" $V -- poll
# Probe replies uvcvideo copes with (uvc_fixup_video_ctrl, uvc_v4l2_try_format): libuvc must stream.
BUG="probe reply with dwMaxPayloadTransferSize 0xffff0400: no alternate setting fits, libuvc can't stream" \
  CHECK_RE='^RESULT mode=poll ' TEST_BIN=api_test run_case api-max-payload-huge bug EMUVC_CONFIG="$CFG/max-payload-huge.toml" -- poll
BUG="probe reply with bFormatIndex/bFrameIndex 0: libuvc can't stream" \
  CHECK_RE='^RESULT mode=poll ' TEST_BIN=api_test run_case api-probe-zero-index bug EMUVC_CONFIG="$CFG/probe-zero-index.toml" -- poll

# A short control reply (GET_CUR(brightness) truncated to 1 byte): typed getters must fail, as they do
# since libuvc#368 (they returned the byte count). With -l only that rule stays strict (api_test's
# typed_rc), the rest of the controls mode is lenient.
CHECK_RE='^RESULT mode=controls ' TEST_BIN=api_test run_case api-short-control-reply pass EMUVC_CONFIG="$CFG/short-control-reply.toml" $V -- -l controls
# The typed controls of a unit the camera lacks must fail. They do since libuvc#368: they dereferenced the
# missing unit (libuvc#85).
CHECK_RE='^RESULT mode=absent ' TEST_BIN=api_test run_case api-absent-selector-unit pass EMUVC_CONFIG="$CFG/synthetic-no-selector.toml" $V -- absent
CHECK_RE='^RESULT mode=absent ' TEST_BIN=api_test run_case api-absent-processing-unit pass EMUVC_CONFIG="$CFG/desc-no-processing-unit.toml" $V -- absent
CHECK_RE='^RESULT mode=absent ' TEST_BIN=api_test run_case api-absent-camera-terminal pass EMUVC_CONFIG="$CFG/desc-no-camera-terminal.toml" $V -- absent
# Every VideoControl GET replies with no data: every typed control must fail (-s), the rest is lenient.
CHECK_RE='^RESULT mode=controls ' TEST_BIN=api_test run_case api-short-control-replies pass EMUVC_CONFIG="$CFG/short-control-replies.toml" $V -- -l -s controls

# Frame intervals: a 0 among the discrete intervals, which libuvc maps to 1 since libuvc#367 (the 0 ended
# its zero-terminated copy, losing the intervals after it), and 24 fps written as 416667 (libuvc#297).
CHECK_RE='^RESULT mode=info ' TEST_BIN=api_test run_case api-desc-zero-interval pass EMUVC_CONFIG="$CFG/desc-zero-interval.toml" $V -- info
BUG="libuvc#297: uvc_get_stream_ctrl_format_size() truncates 10000000 / interval, so 416667 (24 fps) isn't found at 24 fps" \
  CHECK_RE='^RESULT mode=negotiate ' TEST_BIN=api_test run_case api-issue-297-24fps bug EMUVC_CONFIG="$CFG/issue-297-24fps.toml" $V -- negotiate
# Every frame of a high-speed camera above 250 fps (libuvc#267's ELP runs at 260): libuvc's isochronous
# transfers are 32 packets, 4 ms at high speed, and when one completes two frames, the frame libuvc hands
# over is only the second. With an instant consumer (api_test rate, real-time clock), 1 frame in 6 is lost at
# 300 fps, whatever the host.
BUG="libuvc hands over at most one frame per isochronous transfer (32 packets, 4 ms at high speed): above 250 fps it loses 1 - 250/fps of the frames, whatever the consumer" \
  CHECK_RE='^RESULT mode=rate ' TEST_BIN=api_test run_case api-high-fps-300 bug EMUVC_CONFIG="$CFG/high-fps-300.toml" -- rate
# The same on a real camera (its lsusb -v dump, from libuvc's cameras/): the Microsoft LifeCam Show has YUYV
# 640x480 at 666667 only, 15 fps, which libuvc finds at 14 fps.
BUG="libuvc#297: the LifeCam Show's only YUYV 640x480 interval, 666667 (15 fps), isn't found at 15 fps" \
  CHECK_RE='^RESULT mode=negotiate ' TEST_BIN=api_test run_case api-issue-297-lifecam-show bug \
  EMUVC_DEVICE="lsusb:$LSUSB/libuvc-cameras/ms_lifecam_show.txt" $V -- negotiate

# A camera that needs a SET_INTERFACE before any class request (XBox Live Vision): libuvc must stream.
BUG="libuvc probes before sending any SET_INTERFACE (uvcvideo's uvc_video_init selects alt 0 first): the XBox Live Vision camera stalls" \
  CHECK_RE='^RESULT mode=poll ' TEST_BIN=api_test run_case api-need-set-interface bug EMUVC_CONFIG="$CFG/need-set-interface.toml" -- poll

# A method 2 still image larger than the video frames (libuvc#256, libuvc PR #281): it must arrive whole.
BUG="libuvc#256: a method 2 still larger than the video frames doesn't fit the frame buffer, sized from the video's dwMaxVideoFrameSize" \
  CHECK_RE='^RESULT mode=stillbig ' TEST_BIN=api_test run_case api-still-larger bug EMUVC_CONFIG="$CFG/synthetic-default.toml" $V -- stillbig
# Reconfigure an open stream: uvc_stream_ctrl() to a larger frame size between stop and start. libuvc must
# deliver whole frames of the new size, and back (libuvc PR #385).
BUG="libuvc PR #385: uvc_stream_ctrl() keeps the frame buffers uvc_stream_open_ctrl() sized: larger frames overflow them" \
  CHECK_RE='^RESULT mode=restream ' TEST_BIN=api_test run_case api-restream-larger bug EMUVC_CONFIG="$CFG/synthetic-default.toml" $V -- restream
# Stop a polled stream and start it again: the first polls must return frames.
BUG="after uvc_stream_stop() and uvc_stream_start(), uvc_stream_get_frame() returns no frame until the new run's frame sequence (restarted at 1) passes the last one it returned" \
  CHECK_RE='^RESULT mode=repoll ' TEST_BIN=api_test run_case api-repoll bug EMUVC_CONFIG="$CFG/synthetic-default.toml" $V -- repoll
# Stop a stream in the middle of a frame and start it again: the callback must get whole frames only.
BUG="libuvc PR #392: a stream stopped in the middle of a frame keeps that half (got_bytes), and the next run continues it or hands it out" \
  CHECK_RE='^RESULT mode=midstop ' TEST_BIN=api_test run_case api-midstop bug EMUVC_CONFIG="$CFG/synthetic-default.toml" $V -- midstop

# Asynchronous controls (UVC 1.5 2.4.4): completions and a Control Failure Change reach the status callback.
CHECK_RE='async_ok=[2-9] async_failed=1' run_api api-async-completion EMUVC_CONFIG="$CFG/synthetic-async.toml" -- async
# Status packets at the edges of 2.4.2.2: malformed ones are dropped, well-formed ones still arrive.
# (libuvc forwards the reserved bAttribute 9 to the callback: counted as other=1, not checked.)
CHECK_RE='button_events=2 value=[0-9]+ info=[0-9]+ failure=1 min=1 max=1 ' \
  run_api api-status-edge EMUVC_CONFIG="$CFG/status-edge.toml" -- -m 1000 status

# uvc_exit() with a device left open. It closes the devices with DL_FOREACH_SAFE since libuvc#363: with
# DL_FOREACH, uvc_close() freeing each one was a heap-use-after-free under scripts/libuvc-asan.sh.
TEST_BIN=api_test run_case api-exit-open pass EMUVC_CONFIG="$CFG/synthetic-default.toml" $V -- -x open

# A bulk camera that stops streaming only on CLEAR_FEATURE(ENDPOINT_HALT) (libuvc#257): the second stream
# must start (api_test poll reopens the stream).
BUG="libuvc#257: libuvc never stops a bulk stream with CLEAR_FEATURE(ENDPOINT_HALT), as uvcvideo and Windows do, so such a camera keeps streaming and refuses the next commit" \
  CHECK_RE='^RESULT mode=poll ' TEST_BIN=api_test run_case api-bulk-stop-clear-halt bug EMUVC_CONFIG="$CFG/bulk-stop-clear-halt.toml" $V -- poll

# uvc_close() with the status transfer submitted (libuvc PR #335): releasing the VideoControl interface
# kills it (usbfs), libusb reports it as completed, and the callback must not resubmit it to an interface
# the handle no longer holds (the shim reports such transfers as "libusb misuse").
BUG="libuvc PR #335: uvc_close() releases the VideoControl interface with the status transfer submitted, and its callback resubmits the killed transfer" \
  CHECK_RE='^RESULT mode=open ' CHECK_NOT_RE='libusb misuse' TEST_BIN=api_test run_case api-close-status-transfer bug EMUVC_CONFIG="$CFG/synthetic-default.toml" $V -- open

# Interrupt transfers that time out: the host keeps polling and the events that follow arrive.
CHECK_RE='button_events=2 value=1 ' run_api api-status-timeout EMUVC_CONFIG="$CFG/status-timeout.toml" -- -m 1000 status

# A status packet longer than libuvc's status buffer overflows; the events that follow still arrive.
CHECK_RE='button_events=2 ' run_api api-status-overflow EMUVC_CONFIG="$CFG/status-overflow.toml" -- -m 1000 status

# Reshaped extension unit controls ([[device.control]]): libuvc sees the configured size and GET_INFO.
CHECK_RE='XU 5/1 len=33 info=0x01' run_api api-xu-config EMUVC_CONFIG="$CFG/synthetic-xu.toml" -- controls
# The power mode control through libuvc's own API, on a device that checks the value. libuvc's enum
# uvc_device_power_mode used reserved values (0x0b/0x1b) until UVC 1.5 4.2.1.1's 0 and 1 replaced them.
CHECK_RE='uvc_set_power_mode\(UVC_VC_VIDEO_POWER_MODE_FULL\) writes 0x00: Success' \
  TEST_BIN=api_test run_case api-power-mode-enum pass EMUVC_CONFIG="$CFG/synthetic-default.toml" -- controls

# Issue reproductions (configs/issue-*.toml) libuvc handles now: all modes, strict.
for c in issue-193-zero-packet-alt issue-276-get-max-zero-payload issue-282-payload-changes issue-282-larger-payload \
         issue-336-step-zero; do
  CHECK_RE='^RESULT mode=wrap ' run_api "api-$c" EMUVC_CONFIG="$CFG/$c.toml" $V -- -m 1500 all
done

# Devices too broken to stream, injected faults (robust): libuvc may fail, but cleanly. Every mode
# runs in its own process, so that a crash in one doesn't hide the others.
API_MODES="info controls convert poll still multi status async negotiate wrap"
run_api_robust() { # NAME [VAR=val ...]
  local name=$1; shift
  for m in $API_MODES; do
    CHECK_RE="^RESULT mode=$m " TEST_BIN=api_test run_case "$name/$m" robust "$@" -- "$m"
  done
}
# every probe/commit stalls; the device rejects the probe length its UVC version requires; the first
# frames are truncated (libuvc hands them to the callback as they are)
for c in issue-1-probe-stall issue-strict-probe-len issue-garbage-first-frames; do
  run_api_robust "api-$c" EMUVC_CONFIG="$CFG/$c.toml" $V
done
# A ctrl full of leftovers, as on the caller's stack (api_test leftovers, also part of negotiate): libuvc takes
# the fields it doesn't negotiate from GET_MAX(PROBE), what it returns from GET_CUR(PROBE), and goes on when
# they fail. GET_MAX stalls: SET_CUR(PROBE) carries the leftovers, which the emulated camera echoes. Every
# probe request fails: until libuvc#382, libuvc succeeded, with the leftovers as dwMaxVideoFrameSize and
# dwMaxPayloadTransferSize; it returns the error now.
BUG="libuvc#242: when GET_MAX(PROBE) fails, uvc_get_stream_ctrl_format_size() goes on, and SET_CUR(PROBE) sends the caller's uninitialised ctrl fields (wKeyFrameRate, wCompQuality, ...)" \
  CHECK_RE='^RESULT mode=leftovers ' TEST_BIN=api_test run_case api-probe-get-max-stall bug EMUVC_CONFIG="$CFG/probe-get-max-stall.toml" -- leftovers
CHECK_RE='^RESULT mode=leftovers ' TEST_BIN=api_test run_case api-probe-all-stall pass EMUVC_CONFIG="$CFG/probe-all-stall.toml" -- leftovers
# The streaming interface can't be claimed (another program has it): uvc_open() claims the control interface
# first, negotiation the streaming one second. Until libuvc#382, negotiation ignored the failed claim and
# probed the interface anyway.
CHECK_RE='^RESULT mode=claimbusy ' TEST_BIN=api_test run_case api-claim-streaming-busy pass $D $V EMUVC_LIBUSB_FAIL=claim_interface=busy@2 -- claimbusy
# uvc_get_stream_ctrl_frame_desc() (libuvc#384): a frame descriptor at an interval in 100 ns units, which
# uvc_get_stream_ctrl_format_size(), with whole frames per second and the first descriptor of a size, can't
# always ask for. Every descriptor at each interval it offers, the ones it doesn't refused, and a stream on
# a descriptor that repeats a size: two 640x480 YUYV ones at 417083 (23.976 fps, libuvc#297); a camera,
# the LifeCam Show (15 fps only, libuvc#297) and the C930e; continuous intervals, with steps and without.
CHECK_RE='^RESULT mode=framedesc ' run_api api-frame-desc-same-size EMUVC_CONFIG="$CFG/frame-desc-same-size.toml" $V -- framedesc
CHECK_RE='^RESULT mode=framedesc ' run_api api-frame-desc-luxvisions $D $V -- framedesc
CHECK_RE='^RESULT mode=framedesc ' run_api api-frame-desc-c930e $C930E $V -- framedesc
CHECK_RE='^RESULT mode=framedesc ' run_api api-frame-desc-lifecam-show \
  EMUVC_DEVICE="lsusb:$LSUSB/libuvc-cameras/ms_lifecam_show.txt" $V -- framedesc
for c in synthetic-continuous-step issue-336-step-zero; do
  CHECK_RE='^RESULT mode=framedesc ' run_api "api-frame-desc-$c" EMUVC_CONFIG="$CFG/$c.toml" $V -- framedesc
done
# uvc_close() gives the camera back to its kernel driver (emulated: uvcvideo, bound to the video interfaces):
# the shim reports one it doesn't ("camera not given back"). After a stream, which releases the streaming
# interface when it stops; and after negotiation alone, which claims it too: until libuvc#389, uvc_close()
# released only the control interface, which uvcvideo can't bind while the streaming one is claimed.
CHECK_RE='^RESULT frames=' CHECK_NOT_RE='camera not given back' run_case close-after-stream pass $D $V -- -f yuyv -s 640x480 -r 30 -n 5 -t 15
BUG="libuvc#389: uvc_close() releases only the control interface: after negotiation without a stream, uvcvideo doesn't get the camera back" \
  CHECK_RE='^RESULT mode=negclose .* fail=0' CHECK_NOT_RE='camera not given back' TEST_BIN=api_test run_case api-close-after-negotiate bug $D $V -- negclose
# missing descriptors (libuvc#172, #195, #300, #71): no input header in the streaming interface, a VC
# header that lists no streaming interface
for c in desc-no-input-header desc-vc-no-streaming; do
  run_api_robust "api-$c" EMUVC_CONFIG="$CFG/$c.toml" $V
done
# MJPEG frames without SOI through the converters (libjpeg's error handling must recover cleanly)
CHECK_RE='^RESULT mode=convert ' TEST_BIN=api_test run_case api-mjpeg-no-soi-convert robust EMUVC_CONFIG="$CFG/mjpeg-no-soi.toml" $V -- -l convert
# descriptor values at the edges: continuous intervals with min above max, 0 bits per pixel,
# 65535x65535 frames (sizes overflow 32 bits), a 0x0 frame (converting it leaked under ASan until
# libuvc#366: uvc_ensure_frame_size() asks realloc() for 0 bytes, which allocates, and uvc_free_frame()
# freed the data only when data_bytes > 0)
for c in desc-interval-range-inverted desc-zero-bpp desc-huge-size desc-zero-size; do
  run_api_robust "api-$c" EMUVC_CONFIG="$CFG/$c.toml" $V
done

# Unplugged mid-operation (libuvc#152, #53, #16, #146): during a control SET_CUR, and when libuvc selects
# alt 0 to release a streaming interface at close. libuvc may fail, but cleanly (and without leaks under ASan).
CHECK_RE='^RESULT mode=controls ' TEST_BIN=api_test run_case api-disconnect-on-set robust EMUVC_CONFIG="$CFG/disconnect-on-set.toml" $V -- -l controls
CHECK_RE='^RESULT mode=poll ' TEST_BIN=api_test run_case api-disconnect-on-close robust EMUVC_CONFIG="$CFG/disconnect-on-close.toml" -- -l poll
# Unplugged mid-stream with a frame callback (unplug.toml, which the VM test also runs through the real libusb):
# libuvc must give up cleanly. As on Linux, the transfers complete with LIBUSB_TRANSFER_NO_DEVICE, and
# cancelling one fails with NO_DEVICE.
CHECK_RE='disconnected itself' run_case unplug-while-streaming robust EMUVC_LOG=emuvc_usb::host=warn EMUVC_CONFIG="$CFG/unplug.toml" -- \
  -d 1209:0002 -f yuyv -s 640x480 -r 30 -n 300 -t 5
# The same unplug, told to the application (libuvc#141): a poll must return UVC_ERROR_IO once the frames
# before it were returned, and a callback started with UVC_STREAM_NOTIFY_LOSS must get one NULL frame.
BUG="libuvc#141, libuvc PR #396: after an unplug, uvc_stream_get_frame() keeps timing out with no frame" \
  CHECK_RE='^RESULT mode=lost ' TEST_BIN=api_test run_case api-unplug-poll bug EMUVC_CONFIG="$CFG/unplug.toml" $V -- -d 1209:0002 lost
BUG="libuvc#141, libuvc PR #396: no UVC_STREAM_NOTIFY_LOSS, a callback is not told of an unplug" \
  CHECK_RE='^RESULT mode=lostcb ' TEST_BIN=api_test run_case api-unplug-callback bug EMUVC_CONFIG="$CFG/unplug.toml" $V -- -d 1209:0002 lostcb
# Open, stream, stop and close, 20 rounds in one context. libuvc stops its event thread when the last
# device closes: after a reopen, a new one must handle the events. Before libuvc#370, kill_handler_thread
# stayed set, the streams got no data and uvc_stop_streaming() hung (libuvc#227, #261).
CHECK_RE='^RESULT mode=soak ' TEST_BIN=api_test run_case api-soak pass EMUVC_CONFIG="$CFG/synthetic-default.toml" $V -- soak
# Two cameras on one context: closing the first must not stop the event thread while the second streams
# (the other half of libuvc#370's test).
CHECK_RE='^RESULT mode=pair ' TEST_BIN=api_test run_case api-pair pass EMUVC_CONFIG="$CFG/pair.toml" $V -- pair

# Known libuvc bugs (bug): the expected behaviour, XFAIL until libuvc is fixed.
run_api_bug() { # NAME [VAR=val ...]: all modes, strict
  local name=$1; shift
  CHECK_RE='^RESULT mode=wrap ' TEST_BIN=api_test run_case "$name" bug "$@" -- -m 1500 all
}
BUG="one frame descriptor's interval list overruns its bLength: libuvc rejects the whole device" \
  run_api_bug api-desc-interval-count-over EMUVC_CONFIG="$CFG/desc-interval-count-over.toml" $V

# UVC 1.5 encoding units: libuvc skips them since libuvc#358 (it rejected the camera, libuvc#348). A
# synthetic camera with one, and the C930e's UVC 1.5 configuration alone (a compliant UVC 1.5 camera with
# an encoding unit and H.264 on a second streaming interface): libuvc must stream YUYV from interface 1.
CHECK_RE='^RESULT mode=wrap ' run_api api-issue-encoding-unit EMUVC_CONFIG="$CFG/issue-encoding-unit.toml" $V -- -m 1500 all
C930E15=EMUVC_DEVICE=logitech-046d-0843-uvc15
run_case c930e-uvc15-yuyv pass $C930E15 -- -f yuyv -s 640x480 -r 30 -n 30 -t 15
CHECK_RE='^RESULT mode=wrap ' run_api api-c930e-uvc15 $C930E15 $V -- -m 1500 all

# Shim-level libusb failures (EMUVC_LIBUSB_FAIL): libuvc's error paths must neither crash nor hang.
# FAULT[:mode] ; default mode is every mode in one process (lenient).
# submit_transfer_iso counts stream transfers only: the first of a stream (none submitted: the start fails),
# the second (the stream runs on the others), and in poll mode a resubmission from the transfer callback.
for f in get_config_descriptor=io get_active_config_descriptor=io open=access \
         claim_interface=busy detach_kernel_driver=io kernel_driver_active=io set_interface_alt_setting=io \
         clear_halt=io submit_transfer=no_mem@3 submit_transfer_iso=no_mem@1 submit_transfer_iso=no_mem@2 \
         submit_transfer_iso=io@150:poll submit_transfer_interrupt=io@2 alloc_transfer=no_mem@5 alloc_transfer=no_mem \
         get_device_list=io release_interface=not_found release_interface=io \
         detach_kernel_driver=not_found detach_kernel_driver=not_supported \
         control_transfer=pipe@5 control_transfer=pipe@20-60 control_transfer=io@3 \
         get_string_descriptor_ascii=io init_context=no_mem set_configuration=io wrap_sys_device=io open=no_device; do
  m=all; [[ $f == *:* ]] && m=${f##*:} && f=${f%:*}
  CHECK_RE='^RESULT mode=' run_api "api-shimfail-${f//[^a-z_0-9=-]/_}" $D $V "EMUVC_LIBUSB_FAIL=$f" -- -l "$m"
done
# No device descriptor: libuvc finds no device. Mode by mode, as uvc_print_diag used to print an
# uninitialised pointer here.
run_api_robust api-shimfail-get_device_descriptor=io $D $V EMUVC_LIBUSB_FAIL=get_device_descriptor=io

echo "summary: $PASS passed, $FAIL failed, $XFAIL known libuvc bugs (XFAIL), ${#FIXED[@]} fixed upstream (XPASS)"
if [ ${#BUGS[@]} -gt 0 ]; then
  echo "known libuvc bugs:"; printf '  %s\n' "${BUGS[@]/|/: }"
fi
if [ ${#FIXED[@]} -gt 0 ]; then
  echo "fixed upstream? (XPASS: make these pass cases)"; printf '  %s\n' "${FIXED[@]/|/: }"
fi

# ---- Markdown report ----
table() { # "name rc"...
  echo "| case | exit status |"; echo "|---|---|"
  local e; for e in "$@"; do echo "| \`${e% *}\` | $(status "${e##* }") |"; done
}
if [ -n "${LIBUVC_TEST_MARKDOWN:-}" ]; then
  {
    echo "### libuvc suite${LIBUVC_TEST_NAME:+ ($LIBUVC_TEST_NAME)}: $PASS passed, $FAIL failed, $XFAIL known libuvc bugs (XFAIL), ${#FIXED[@]} passing now (XPASS)"
    echo
    echo "libuvc: $LIBUVC_DESC at \`$LIBUVC_COMMIT\`"
    echo
    if [ $FAIL -gt 0 ]; then echo "Failed cases:"; echo; table "${FAILED[@]}"; echo; fi
    bugs() { # "name|reference"...
      echo "| case | bug |"; echo "|---|---|"
      local e; for e in "$@"; do echo "| \`${e%%|*}\` | ${e#*|} |"; done
    }
    if [ ${#FIXED[@]} -gt 0 ]; then
      echo "**XPASS: known libuvc bugs that pass now.** Fixed upstream? Make these \`pass\` cases:"
      echo; bugs "${FIXED[@]}"; echo
    fi
    if [ ${#BUGS[@]} -gt 0 ]; then
      echo "Known libuvc bugs, still failing (XFAIL):"; echo; bugs "${BUGS[@]}"; echo
    fi
  } >> "$LIBUVC_TEST_MARKDOWN"
fi
[ $FAIL -eq 0 ]
