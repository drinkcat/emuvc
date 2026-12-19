#!/usr/bin/env bash
# USB/IP against Windows: `emuvc usbip` attached with usbip-win2, the cameras bound by Windows'
# own drivers (usbccgp, usbvideo, WinUSB), and libuvc through the real libusb (WinUSB backend).
# The Windows counterpart of scripts/vm-usbip-test.sh, for an MSYS2 (UCRT64) shell on a
# throwaway Windows machine such as a CI runner: it needs administrator rights and usbip-win2
# installed (CI: the release installer, silently), and the libuvc build of
# scripts/libuvc-test.sh (target/libuvc-build).
# usage: scripts/windows-usbip-test.sh
set -u
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
EMUVC="$ROOT/target/debug/emuvc.exe"
TESTS="$ROOT/target/libuvc-build/tests"
USBIP="${USBIP:-/c/Program Files/USBip/usbip.exe}"
WORK="$ROOT/target/windows-usbip"
fail=0
step() { echo; echo "== $*"; }
check() {
  local rc=0
  "$@" || rc=$?
  if [ $rc = 0 ]; then echo "PASS: $*"; return; fi
  echo "FAIL (rc=$rc): $*"; fail=1
  # A crash: run it again under gdb for a backtrace (MSYS2's gdb, when installed).
  if [ $rc -ge 128 ] && command -v gdb >/dev/null; then
    gdb -q -batch -ex run -ex bt -ex 'thread apply all bt' --args "$@" 2>&1 | tail -n 80
  fi
}
ps() { powershell.exe -NoProfile -NonInteractive -Command "$@" | tr -d '\r'; }

[ -x "$EMUVC" ] && [ -x "$TESTS/stream_test.exe" ] && [ -x "$USBIP" ] || {
  echo "needs $EMUVC, $TESTS/stream_test.exe (scripts/libuvc-test.sh) and $USBIP" >&2; exit 2
}
mkdir -p "$WORK"
# The real libusb: MSYS2's, from PATH, not the shim scripts/libuvc-test.sh puts next to the tests.
rm -f "$TESTS/libusb-1.0.dll"

# Each device once: Windows keeps what it learnt of a VID:PID (MS OS descriptors) until reboot.
#  1-1 synthetic 1209:0001, WinUSB: libuvc through libusb
#  1-2 Logitech C930e 046d:0843, WinUSB: libuvc through libusb
#  1-3 Luxvisions 30c9:0052, usbvideo (RGB + IR): its BOS announces an MS OS 2.0 descriptor set
cat >"$WORK/usbip.toml" <<'EOF'
[[device]]
model = "synthetic"
winusb = true

[[device]]
model = "logitech-046d-0843"
winusb = true

[[device]]
model = "luxvisions-30c9-0052"
EOF
# The server lives as long as this script: CI kills what a step leaves behind.
EMUVC_LOG="${EMUVC_LOG:-info}" "$EMUVC" usbip -c "$WORK/usbip.toml" >"$WORK/usbip.log" 2>&1 &
server=$!
trap '"$USBIP" detach --all >/dev/null 2>&1; kill $server 2>/dev/null' EXIT
sleep 2
"$USBIP" list -r 127.0.0.1 || { cat "$WORK/usbip.log"; exit 2; }
for b in 1-1 1-2 1-3; do "$USBIP" attach -r 127.0.0.1 -b "$b" || fail=1; done
"$USBIP" port

# service INSTANCE_ID_PATTERN: the driver Windows runs for the present device(s) matching it.
service() {
  ps "Get-PnpDevice -PresentOnly | Where-Object { \$_.InstanceId -match '$1' } |
    ForEach-Object { (Get-PnpDeviceProperty -InstanceId \$_.InstanceId -KeyName DEVPKEY_Device_Service).Data + ' ' + \$_.Status }"
}
# wait_service PATTERN SERVICE: the function is bound to SERVICE and started (OK), within 30 s.
wait_service() {
  local i s
  for i in $(seq 30); do
    s=$(service "$1")
    [ "$s" = "$2 OK" ] && return 0
    sleep 1
  done
  echo "  $1: ${s:-not present}, not $2 OK"
  return 1
}

step "Windows enumeration"
check wait_service 'VID_1209&PID_0001\\' usbccgp
check wait_service 'VID_1209&PID_0001&MI_00' WINUSB
check wait_service 'VID_046D&PID_0843\\' usbccgp
check wait_service 'VID_046D&PID_0843&MI_00' WINUSB
check wait_service 'VID_30C9&PID_0052\\' usbccgp
check wait_service 'VID_30C9&PID_0052&MI_00' usbvideo
check wait_service 'VID_30C9&PID_0052&MI_02' usbvideo
ps "Get-PnpDevice -PresentOnly | Where-Object { \$_.InstanceId -match 'VID_(1209|046D|30C9)' } |
  Sort-Object InstanceId | Format-Table -AutoSize Status, Class, FriendlyName, InstanceId"

step "libuvc through the real libusb (WinUSB)"
# The Luxvisions too: libuvc lists it, though usbvideo has it.
check sh -c "'$TESTS/stream_test.exe' --list | grep -q 'devices: 3'"
"$TESTS/stream_test.exe" --list
# As in the VM test: over USB/IP frames can arrive in bursts, and libuvc hands its callback the
# newest completed frame only.
check "$TESTS/stream_test.exe" -d 1209:0001 -f yuyv -s 640x480 -r 30 -n 30 -t 20 --max-gaps 2
check "$TESTS/stream_test.exe" -d 1209:0001 -f mjpeg -s 640x480 -r 30 -n 30 -t 20 --max-gaps 2
check "$TESTS/stream_test.exe" -d 046d:0843 -f mjpeg -s 1280x720 -r 30 -n 30 -t 20 --max-gaps 2
check "$TESTS/stream_test.exe" -d 046d:0843 -f yuyv -s 640x480 -r 30 -n 30 -t 20 --max-gaps 2
check "$TESTS/stream_test.exe" -d 046d:0843 --controls
check "$TESTS/api_test.exe" -d 1209:0001 info controls

if [ -n "${WINDOWS_USBIP_REPEAT:-}" ]; then
  step "WIP: repeat under gdb"
  for i in $(seq "$WINDOWS_USBIP_REPEAT"); do
    for args in "-d 1209:0001 -f mjpeg -s 640x480 -r 30 -n 30 -t 20" "-d 046d:0843 -f mjpeg -s 1280x720 -r 30 -n 10 -t 20"; do
      # shellcheck disable=SC2086
      out=$(gdb -q -batch -ex run -ex bt -ex 'thread apply all bt' --args "$TESTS/stream_test.exe" $args 2>&1)
      if echo "$out" | grep -q "received signal"; then echo "CRASH ($i: $args)"; echo "$out" | tail -n 120; fi
    done
  done
  echo "repeat done"
fi

step "server log"
grep -vE 'emuvc_uvc::function|SETUP\[(a1|21) ' "$WORK/usbip.log" | tail -n 40

echo
[ $fail = 0 ] && echo "windows-usbip-test: all passed" || echo "windows-usbip-test: FAILED"
exit $fail
