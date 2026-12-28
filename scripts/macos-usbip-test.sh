#!/usr/bin/env bash
# shellcheck disable=SC2329 # functions run through check
# USB/IP against macOS: `emuvc usbip` attached with usbip-macos (IOUSBHostControllerInterface),
# the cameras enumerated by macOS, and libuvc through the real libusb (Homebrew's, IOKit backend).
# The macOS counterpart of scripts/vm-usbip-test.sh, for a throwaway Mac such as a CI
# runner: it needs passwordless sudo, usbip-macos's signed app (USBIP=its executable) and the
# libuvc build of scripts/libuvc-test.sh (target/libuvc-build), and swiftc (Xcode's command line
# tools) for tests/macos/avf_capture.swift. See docs/MACOS.md.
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

# AVFoundation's capture tool. macOS kills a process that asks for the camera without an
# NSCameraUsageDescription: a command line tool carries it in an embedded Info.plist.
cat >"$WORK/Info.plist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>CFBundleIdentifier</key><string>dev.emuvc.avf-capture</string>
  <key>CFBundleName</key><string>avf_capture</string>
  <key>NSCameraUsageDescription</key><string>Captures emuvc's emulated cameras.</string>
</dict></plist>
EOF
AVF="$WORK/avf_capture"
xcrun swiftc -O -o "$AVF" "$ROOT/tests/macos/avf_capture.swift" \
  -Xlinker -sectcreate -Xlinker __TEXT -Xlinker __info_plist -Xlinker "$WORK/Info.plist" || exit 2

#  1-1 synthetic 1209:0001, bulk streaming: usbip-macos has no isochronous transfers
#  1-2 Luxvisions 30c9:0052, isochronous: enumeration and controls only
#  1-3 synthetic 1209:0002, bulk, MJPEG only: AVFoundation's MJPEG apart from 1-1's NV12
cat >"$WORK/usbip.toml" <<'EOF'
[[device]]
model = "synthetic"
synthetic = { transfer = "bulk" }

[[device]]
model = "luxvisions-30c9-0052"

[[device]]
model = "synthetic"
synthetic = { transfer = "bulk", product_id = 2, formats = ["mjpeg"] }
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
for b in 1-1 1-2 1-3; do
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
for b in 1-1 1-2 1-3; do echo "-- attach $b"; cat "$WORK/attach-$b.log"; done
info wait_camera synthetic
info wait_camera 'Integrated\|30c9\|Luxvisions'
system_profiler SPCameraDataType

step "AVFoundation: macOS's camera driver"
# Before libuvc, which detaches that driver. A process sees frames only with the camera
# permission (TCC), which macOS asks the user for in a dialog: on a throwaway runner, whose
# provisioning gives root write access to the TCC databases, grant it to the capture tool and to
# each process above it (TCC may hold any of them responsible).
UTCC="$HOME/Library/Application Support/com.apple.TCC/TCC.db"
STCC="/Library/Application Support/com.apple.TCC/TCC.db"
clients=("$AVF")
p=$$
while [ "${p:-0}" -gt 1 ]; do
  ps -o pid=,ppid=,comm= -p "$p"
  clients+=("$(ps -o comm= -p "$p")")
  p=$(ps -o ppid= -p "$p" | tr -d ' ')
done
now=$(date +%s)
for c in "${clients[@]}"; do
  case $c in /*) ;; *) continue ;; esac
  for db in "$UTCC" "$STCC"; do
    sudo sqlite3 "$db" "INSERT OR REPLACE INTO access VALUES('kTCCServiceCamera','$c',1,2,4,1,NULL,NULL,0,'UNUSED',NULL,0,$now,NULL,NULL,'UNUSED',$now)" \
      || echo "could not grant $c the camera in $db"
  done
done
for db in "$UTCC" "$STCC"; do
  echo "-- $db"
  info sudo sqlite3 "$db" "select service, client, client_type, auth_value from access"
done
info "$AVF" --list
# AVFoundation names each format by what it delivers: YUYV is 'yuvs', NV12 and MJPEG (decoded)
# are '420v', and emuvc's H.264, which has no picture to decode, '2vuy'.
# The first stream after macOS enumerates the camera loses a burst of frames (5 to 8, around the
# tenth): a warm-up that decides nothing, then the same stream again.
info "$AVF" --device 1209:0001 --format yuvs --size 640x480 --fps 30 -n 30 -t 20 --max-gaps 2 --skip 10
check "$AVF" --device 1209:0001 --format yuvs --size 640x480 --fps 30 -n 30 -t 20 --max-gaps 2 --skip 10
check "$AVF" --device 1209:0001 --format 420v --size 640x480 --fps 30 -n 30 -t 20 --max-gaps 2 --skip 10
check "$AVF" --device 1209:0002 --format 420v --size 640x480 --fps 30 -n 30 -t 20 --max-gaps 2 --skip 10
# Isochronous, like libuvc's attempt below.
info "$AVF" --device 30c9:0052 --format yuvs --size 640x480 --fps 30 -n 10 -t 10
info sudo "$AVF" --device 1209:0001 --size 640x480 -n 10 -t 10

step "libuvc through the real libusb, without root"
# macOS's camera driver holds UVC interfaces: libusb detaches it only for root (or an
# entitlement), so libuvc should not open the cameras here.
check sh -c "'$TESTS/stream_test' --list | grep -q 'devices: 3'"
"$TESTS/stream_test" --list
info "$TESTS/stream_test" -d 1209:0001 -f yuyv -s 640x480 -r 30 -n 10 -t 10

step "double-open-probe: a second uvc_open() of an open camera (LIBUSB_DEBUG=4)"
for d in 1209:0001 046d:0843; do
  echo "-- $d"
  sudo env LIBUSB_DEBUG=4 "$TESTS/api_test" -d $d info >"$WORK/doubleopen-${d/:/-}.log" 2>&1 || echo "(api_test exit $?)"
  sed -n '/^DOUBLEOPEN begin/,/^DOUBLEOPEN end/p' "$WORK/doubleopen-${d/:/-}.log" | head -400
  grep -a 'libusb: info\|libusb v\|version' "$WORK/doubleopen-${d/:/-}.log" | head -5
done

step "libuvc through the real libusb, as root"
# As in the VM test: over USB/IP frames can arrive in bursts, and libuvc hands its callback the
# newest completed frame only.
check sudo "$TESTS/stream_test" -d 1209:0001 -f yuyv -s 640x480 -r 30 -n 30 -t 20 --max-gaps 2
check sudo "$TESTS/stream_test" -d 1209:0001 -f mjpeg -s 640x480 -r 30 -n 30 -t 20 --max-gaps 2
check sudo "$TESTS/api_test" -d 1209:0001 info controls
check sudo "$TESTS/stream_test" -d 30c9:0052 --controls
# Isochronous: expected to fail (usbip-macos's README), here to see how.
info sudo "$TESTS/stream_test" -d 30c9:0052 -f mjpeg -s 640x480 -r 30 -n 10 -t 10

step "AVFoundation after libuvc"
# libuvc detached macOS's driver to stream as root: closing the camera must give it back.
check "$AVF" --device 1209:0001 --format yuvs --size 640x480 --fps 30 -n 30 -t 20 --max-gaps 2 --skip 10
check "$AVF" --device 1209:0001 --format 420v --size 640x480 --fps 30 -n 30 -t 20 --max-gaps 2 --skip 10

step "libuvc#389: AVFoundation after negotiation without a stream"
# As root, negotiation without a stream detaches macOS's driver too. libusb captures the whole device at the
# first detach, and gives it back to macOS's driver when as many reattaches have followed. Until libuvc#389,
# uvc_close() released only the control interface: one reattach short. api_test stays after the close (-H),
# to see whether the camera is back then, and once it exits. Info only, until libuvc#389 is merged.
avf_vga() { "$AVF" --device 1209:0001 --format yuvs --size 640x480 --fps 30 -n 30 -t 20 --max-gaps 2 --skip 10; }
# shellcheck disable=SC2024 # the log is ours, not root's
sudo "$TESTS/api_test" -d 1209:0001 -H 30000 negclose >"$WORK/negclose.log" 2>&1 &
neg=$!
for _ in $(seq 100); do grep -q '^HOLD' "$WORK/negclose.log" && break; sleep 0.1; done
held="not back"; avf_vga && held=back
wait $neg
grep -E '^ *FAIL|^HOLD|^RESULT|^usb' "$WORK/negclose.log"
exited="not back"; avf_vga && exited=back
echo "INFO: after negotiation and uvc_close(), the camera is $held to macOS's driver while libuvc's process lives, $exited once it exits"

step "server log"
grep -vE 'emuvc_uvc::function|SETUP\[(a1|21) ' "$WORK/usbip.log" | tail -n 40

echo
[ $fail = 0 ] && echo "macos-usbip-test: all passed" || echo "macos-usbip-test: FAILED"
exit $fail
