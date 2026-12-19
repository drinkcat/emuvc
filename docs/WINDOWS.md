# Windows

Two ways to put libuvc on Windows in front of emuvc, both run by CI on a Windows Server
runner. libuvc builds on Windows with libuvc#372 (MinGW and Visual Studio); until it is merged, the Windows jobs build
drinkcat/libuvc `windows-test` (#372 and #373).

## The libuvc suite, through the libusb shim

`scripts/libuvc-test.sh` runs in an MSYS2 UCRT64 shell as it does on Linux (`cmake`, `gcc`,
`pkgconf`, `libjpeg-turbo`, `libusb` from MSYS2; Rust's MSVC toolchain for the shim). Windows
has no `LD_PRELOAD`: a program loads the DLLs next to it before any other, so the script puts
libuvc's DLL there and the shim as `libusb-1.0.dll`. `emuvc run` does the same with `PATH`
(a directory of its own, first, holding the shim as `libusb-1.0.dll`), unless the program has a
`libusb-1.0.dll` of its own next to it.

- UCRT64 matters: the shim (MSVC) and the MinGW programs then share one C runtime, so one heap
  (`libusb_free_transfer` frees buffers libuvc allocated).
- The shim asks Windows for 1 ms timers (`timeBeginPeriod`): by default, every short wait (a
  5 ms poll, a transfer timeout) lasts a 15.6 ms tick.
- `api_test.c` has a watchdog thread in place of `SIGALRM`, a temporary file in place of
  `open_memstream`, and looks up optional libuvc functions in `libuvc.dll` (no weak imports).
- The script's temporary file must not be `$TMP`: MSYS2 exports it, and the programs' temporary
  directory would be a file.

## USB/IP: Windows' own drivers and the real libusb

`scripts/windows-usbip-test.sh` (MSYS2 shell, administrator) serves three cameras with `emuvc
usbip`, attaches them with [usbip-win2](https://github.com/vadimgrn/usbip-win2), and checks:

- enumeration by Windows: the composite driver (usbccgp) on each device, usbvideo on the
  Luxvisions RGB and IR functions, WinUSB on the functions of the `winusb = true` devices;
- libuvc through the real libusb (MSYS2's, WinUSB backend): listing, isochronous YUYV and MJPEG
  streams, controls, `api_test`.

usbip-win2's release drivers are signed: its installer runs silently (`/VERYSILENT`) on a CI
runner, without test signing and without the reboot it asks for. Things learnt on the way:

- **The runner kills what a step started when the step ends.** The server, the attach and the
  tests are one script, one step.
- **MS OS 2.0 descriptors.** When a BOS announces an MS OS 2.0 descriptor set, Windows reads it
  during enumeration and fails the device (Code 10) if the request stalls. Linux never asks, so
  a model copied from a real camera may lack the set (the Luxvisions does: its real set is
  1248 bytes). The device answers with its `Descriptors::ms_os20` if it has one, else with a
  placeholder of the announced length that changes nothing (`emuvc_usb::msos`).
- **WinUSB for libusb.** libusb reaches a camera on Windows only through WinUSB (or libusbK,
  UsbDk), never through usbvideo. `winusb = true` gives a device MS OS 2.0 descriptors binding
  WinUSB to its video functions, with a DeviceInterfaceGUID libusb finds, and no INF to install.
  Windows remembers a VID:PID's MS OS descriptors until reboot: one device per VID:PID.
- DirectShow and Media Foundation found no camera on Windows Server, even with the
  Server-Media-Foundation feature installed and the Frame Server running, though usbvideo binds
  and its interfaces are enabled. Not tested, so far.
- A crash of `stream_test.exe` or `api_test.exe` leaves a dump (Windows Error Reporting), which
  CI analyses with `cdb` and uploads with the programs.
