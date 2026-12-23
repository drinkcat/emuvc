# Windows

libuvc on Windows in front of emuvc, run by CI on a Windows Server runner. libuvc builds on
Windows with libuvc#372 (MinGW and Visual Studio); until it is merged, the Windows jobs build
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
