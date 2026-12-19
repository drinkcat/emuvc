#!/usr/bin/env bash
# shellcheck disable=SC2329 # functions run through check
# USB/IP against macOS: `emuvc usbip` attached with usbip-macos (IOUSBHostControllerInterface),
# the cameras enumerated by macOS, and libuvc through the real libusb (Homebrew's, IOKit backend).
# The macOS counterpart of scripts/vm-usbip-test.sh, for a throwaway Mac such as a CI
# runner: it needs passwordless sudo, usbip-macos's signed app (USBIP=its executable) and the
# libuvc build of scripts/libuvc-test.sh (target/libuvc-build). See docs/MACOS.md.
# usage: USBIP=/path/to/usbip.app/Contents/MacOS/usbip-macos scripts/macos-usbip-test.sh
set -u
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
EMUVC="$ROOT/target/debug/emuvc"
TESTS="$ROOT/target/libuvc-build/tests"
USBIP="${USBIP:-/Applications/usbip.app/Contents/MacOS/usbip-macos}"
WORK="$ROOT/target/macos-usbip"
fail=0
step() { echo; echo "== $*"; }
check() {
  local rc=0
  "$@" || rc=$?
  if [ $rc = 0 ]; then echo "PASS: $*"; return; fi
  echo "FAIL (rc=$rc): $*"; fail=1
}
# info CMD...: runs CMD for its output and exit status, which decide nothing.
info() {
  local rc=0
  "$@" || rc=$?
  echo "INFO (rc=$rc): $*"
}

[ -x "$EMUVC" ] && [ -x "$TESTS/stream_test" ] && [ -x "$USBIP" ] || {
  echo "needs $EMUVC, $TESTS/stream_test (scripts/libuvc-test.sh) and $USBIP" >&2; exit 2
}
mkdir -p "$WORK"

#  1-1 synthetic 1209:0001, bulk streaming: usbip-macos has no isochronous transfers
#  1-2 Luxvisions 30c9:0052, isochronous: enumeration and controls only
cat >"$WORK/usbip.toml" <<'EOF'
[[device]]
model = "synthetic"
synthetic = { transfer = "bulk" }

[[device]]
model = "luxvisions-30c9-0052"
EOF
# The server and the attachments live as long as this script: CI kills what a step leaves behind.
EMUVC_LOG="${EMUVC_LOG:-info}" "$EMUVC" usbip -c "$WORK/usbip.toml" >"$WORK/usbip.log" 2>&1 &
server=$!
pids=()
cleanup() {
  [ ${#pids[@]} = 0 ] || sudo kill "${pids[@]}" 2>/dev/null
  sleep 1
  kill "$server" 2>/dev/null
}
trap cleanup EXIT
sleep 2
"$USBIP" -r 127.0.0.1 list || { cat "$WORK/usbip.log"; exit 2; }
# An attachment lasts as long as its usbip-macos process.
for b in 1-1 1-2; do
  # shellcheck disable=SC2024 # the log is ours, not root's
  sudo "$USBIP" -r 127.0.0.1 attach --busid "$b" >"$WORK/attach-$b.log" 2>&1 &
  pids+=($!)
done

# wait_usb VID: macOS enumerated a device with that vendor id (decimal, as ioreg prints it), within 30 s.
wait_usb() {
  for _ in $(seq 30); do
    ioreg -p IOUSB -l -w0 | grep -q "\"idVendor\" = $1\$" && return 0
    sleep 1
  done
  return 1
}
# wait_camera NAME: the camera system (AVFoundation) lists a camera NAME, within 30 s.
wait_camera() {
  for _ in $(seq 30); do
    system_profiler SPCameraDataType 2>/dev/null | grep -qi "$1" && return 0
    sleep 1
  done
  return 1
}

step "macOS enumeration"
check wait_usb 4617   # 0x1209
check wait_usb 12489  # 0x30c9
ioreg -p IOUSB -w0
for b in 1-1 1-2; do echo "-- attach $b"; cat "$WORK/attach-$b.log"; done
info wait_camera synthetic
info wait_camera 'Integrated\|30c9\|Luxvisions'
system_profiler SPCameraDataType

step "libuvc through the real libusb, without root"
# macOS's camera driver holds UVC interfaces: libusb detaches it only for root (or an
# entitlement), so libuvc should not open the cameras here.
check sh -c "'$TESTS/stream_test' --list | grep -q 'devices: 2'"
"$TESTS/stream_test" --list
info "$TESTS/stream_test" -d 1209:0001 -f yuyv -s 640x480 -r 30 -n 10 -t 10

step "libuvc through the real libusb, as root"
# As in the VM test: over USB/IP frames can arrive in bursts, and libuvc hands its callback the
# newest completed frame only.
check sudo "$TESTS/stream_test" -d 1209:0001 -f yuyv -s 640x480 -r 30 -n 30 -t 20 --max-gaps 2
check sudo "$TESTS/stream_test" -d 1209:0001 -f mjpeg -s 640x480 -r 30 -n 30 -t 20 --max-gaps 2
check sudo "$TESTS/api_test" -d 1209:0001 info controls
check sudo "$TESTS/stream_test" -d 30c9:0052 --controls
# Isochronous: expected to fail (usbip-macos's README), here to see how.
info sudo "$TESTS/stream_test" -d 30c9:0052 -f mjpeg -s 640x480 -r 30 -n 10 -t 10

step "server log"
grep -vE 'emuvc_uvc::function|SETUP\[(a1|21) ' "$WORK/usbip.log" | tail -n 40

echo
[ $fail = 0 ] && echo "macos-usbip-test: all passed" || echo "macos-usbip-test: FAILED"
exit $fail
