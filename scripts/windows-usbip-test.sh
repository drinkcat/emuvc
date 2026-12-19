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

[[device]]
model = "synthetic"
product = "Synthetic usbvideo"
synthetic = { product_id = 0x0002 }
EOF
# WIP: the Luxvisions descriptors as a generic device, without BOS (bcdUSB 2.00), PID 0x0053.
printf '\n[[device]]\nmodel = "generic"\ndescriptors = "%s"\n' "$(cygpath -m "$ROOT/scripts/wip/30c9_0053-nobos.descriptors.bin")" >>"$WORK/usbip.toml"
# WIP: and again, PID 0x0054, with every extension unit's GUID changed (no Microsoft XU).
printf '\n[[device]]\nmodel = "generic"\ndescriptors = "%s"\n[[device.patch]]\ntarget = { iface = "vc", subtype = 0x06 }\nevery = true\nset = [[4, 0x00]]\n' "$(cygpath -m "$ROOT/scripts/wip/30c9_0054-nobos.descriptors.bin")" >>"$WORK/usbip.toml"
cat "$WORK/usbip.toml"
# The server lives as long as this script: CI kills what a step leaves behind.
EMUVC_LOG="${EMUVC_LOG:-info,emuvc_uvc::function=debug}" "$EMUVC" usbip -c "$WORK/usbip.toml" >"$WORK/usbip.log" 2>&1 &
server=$!
trap '"$USBIP" detach --all >/dev/null 2>&1; kill $server 2>/dev/null' EXIT
sleep 2
"$USBIP" list -r 127.0.0.1 || { cat "$WORK/usbip.log"; exit 2; }
for b in 1-1 1-2 1-3 1-4 1-5 1-6; do "$USBIP" attach -r 127.0.0.1 -b "$b" || fail=1; done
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
check wait_service 'VID_30C9&PID_0053&MI_00' usbvideo
ps "Get-PnpDevice -PresentOnly | Where-Object { \$_.InstanceId -match 'VID_(1209|046D|30C9)' } |
  Sort-Object InstanceId | Format-Table -AutoSize Status, Class, FriendlyName, InstanceId"

step "libuvc through the real libusb (WinUSB)"
# The Luxvisions too: libuvc lists it, though usbvideo has it.
check sh -c "'$TESTS/stream_test.exe' --list | grep -q 'devices: 6'"
"$TESTS/stream_test.exe" --list
# As in the VM test: over USB/IP frames can arrive in bursts, and libuvc hands its callback the
# newest completed frame only.
check "$TESTS/stream_test.exe" -d 1209:0001 -f yuyv -s 640x480 -r 30 -n 30 -t 20 --max-gaps 2
check "$TESTS/stream_test.exe" -d 1209:0001 -f mjpeg -s 640x480 -r 30 -n 30 -t 20 --max-gaps 2
check "$TESTS/stream_test.exe" -d 046d:0843 -f mjpeg -s 1280x720 -r 30 -n 30 -t 20 --max-gaps 2
check "$TESTS/stream_test.exe" -d 046d:0843 -f yuyv -s 640x480 -r 30 -n 30 -t 20 --max-gaps 2
check "$TESTS/stream_test.exe" -d 046d:0843 --controls
check "$TESTS/api_test.exe" -d 1209:0001 info controls

# WIP: DirectShow and Media Foundation, through usbvideo (Luxvisions).
# Desktop apps' camera consent: Deny for the runner's user (HKCU), and both APIs then fail to open.
cat >"$WORK/consent.ps1" <<'PS'
foreach ($r in 'HKLM:', 'HKCU:') {
  $k = "$r\SOFTWARE\Microsoft\Windows\CurrentVersion\CapabilityAccessManager\ConsentStore\webcam"
  New-Item -Force "$k\NonPackaged" | Out-Null
  Set-ItemProperty $k -Name Value -Value Allow
  Set-ItemProperty "$k\NonPackaged" -Name Value -Value Allow
}
PS
powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "$(cygpath -w "$WORK/consent.ps1")" | tr -d '\r'
gcc -O1 -o "$WORK/mfenum.exe" "$ROOT/scripts/wip/mfenum.c" -lmfplat -lmf -lmfreadwrite -lmfuuid -lole32
# new_log: the server log lines since the last call (Luxvisions, streaming only).
log_at=0
new_log() {
  local n; n=$(wc -l <"$WORK/usbip.log")
  tail -n +$((log_at + 1)) "$WORK/usbip.log" | head -n $((n - log_at)) | grep -iE 'lux|30c9|stream|alt|interface' | grep -vE 'SETUP\[(a1|21) ' | tail -n 15 | sed 's/^/    server: /'
  log_at=$n
}
new_log >/dev/null

step "WIP: DirectShow"
ffmpeg -hide_banner -list_devices true -f dshow -i dummy 2>&1 | grep '"'
ffmpeg -hide_banner -f dshow -list_options true -i video="Integrated Camera" 2>&1 | grep -E 'yuyv422.*640x480|mjpeg.*640x480' | sort -u
ffmpeg -hide_banner -f dshow -list_options true -i video="Integrated IR Camera" 2>&1 | grep -E 'vcodec|pixel_format' | sort -u | head
dshow() { # NAME OUT_FMT CHECK_FMT SIZE INPUT_OPTS...
  local name=$1 fmt=$2 cf=$3 size=$4; shift 4
  rm -f "$WORK/ds.raw"
  timeout 60 ffmpeg -hide_banner -loglevel warning -f dshow -video_size "$size" "$@" -i video="$name" \
    -frames:v 30 -f rawvideo -pix_fmt "$fmt" "$WORK/ds.raw"
  echo "  ffmpeg rc=$? $(stat -c %s "$WORK/ds.raw" 2>/dev/null) bytes"
  check "$EMUVC" check-frames -f "$cf" -s "$size" "$WORK/ds.raw"
  new_log
}
dshow "Integrated Camera" yuyv422 yuyv 640x480 -pixel_format yuyv422
dshow "Integrated Camera" yuyv422 yuyv 640x480 -vcodec mjpeg
dshow "Integrated IR Camera" gray grey 640x360
dshow "Synthetic usbvideo" yuyv422 yuyv 640x480 -pixel_format yuyv422

step "WIP: Media Foundation"
"$WORK/mfenum.exe" | grep -vE 'type ([3-9]|1[0-9]+):'
while IFS='|' read -r dev type size; do
  echo "-- mfenum $dev $type $size"
  # shellcheck disable=SC2086
  n0=$(wc -l <"$WORK/usbip.log")
  timeout 60 "$WORK/mfenum.exe" "$dev" $type $size; echo "  rc=$?"
  tail -n +$((n0 + 1)) "$WORK/usbip.log" | grep 'emuvc_uvc::function' | sed -E 's/^\[[^]]*\] *//; s/ -> .*//' | sort | uniq -c | sort -rn | head -n 25 | sed 's/^/    ctrl: /'
  new_log
done <<'LIST'
pid_0052&mi_00|YUY2|640x480
pid_0053&mi_00|YUY2|640x480
pid_0054&mi_00|YUY2|640x480
pid_0054&mi_02||
pid_0002|YUY2|640x480
LIST
ps "Get-WinEvent -LogName Application -MaxEvents 200 -ErrorAction SilentlyContinue | Where-Object { \$_.ProviderName -match 'FrameServer|Camera|Media|Application Error' } | Select-Object -First 8 | Format-List TimeCreated, ProviderName, Id, Message"
ps "Get-WinEvent -ListLog *Camera*, *FrameServer*, *MediaFoundation* -ErrorAction SilentlyContinue | Where-Object RecordCount | ForEach-Object { '== ' + \$_.LogName; Get-WinEvent -LogName \$_.LogName -MaxEvents 15 | Format-Table -AutoSize -Wrap TimeCreated, Id, LevelDisplayName, Message }"

step "server log"
grep -vE 'emuvc_uvc::function|SETUP\[(a1|21) ' "$WORK/usbip.log" | tail -n 40

echo
[ $fail = 0 ] && echo "windows-usbip-test: all passed" || echo "windows-usbip-test: FAILED"
exit $fail
