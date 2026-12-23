# macOS

The libuvc suite runs on macOS through the libusb shim, in CI on a `macos-latest` runner (Apple
silicon). The emulated devices behave as on Linux: the job catches libuvc problems with the
macOS build (clang, Apple's libc and threads, timing) rather than copying how libusb behaves on
macOS.

## The libusb shim

macOS binds a program's libusb calls to the library they came from by name (two-level
namespace), so preloading the shim (`DYLD_INSERT_LIBRARIES`) would not replace them. dyld does
look up a library's file name in `DYLD_LIBRARY_PATH` first, whatever full path the program
names: `scripts/libuvc-test.sh` and `emuvc run` put the shim, as `libusb-1.0.0.dylib`, in a
directory of its own and set `DYLD_LIBRARY_PATH` to it.

- dyld refuses a library whose compatibility version is lower than the one the program was
  linked against: the shim claims 100.0.0 (`crates/emuvc-libusb/build.rs`).
- macOS drops `DYLD_*` variables for its protected programs (`/usr/bin`, `/bin/sh`, `/bin/bash`):
  set the variable last, with `env` or `emuvc run`, right in front of the program. A shell
  script in between loses it.
- The script needs Homebrew's `bash` (macOS has 3.2), `coreutils` (`gtimeout`), `pkgconf`,
  `libusb` and `jpeg-turbo`.
- libuvc submits 20 transfers per stream on macOS, not 100 (`LIBUVC_NUM_TRANSFER_BUFS`): the
  usbfs memory case on a bulk camera never reaches its limit there, and doesn't run.
- Short waits: on the runners (Apple silicon VMs) an ordinary thread's 2 ms wait lasts about
  9 ms, whatever its QoS class, and every control transfer waited several (the suite took 45
  minutes). The host engine thread asks for Mach's time-constraint policy, as audio threads do:
  its waits then last about what they ask.
- A case that crashes runs again under `lldb` (Xcode's, on the runners), for a backtrace in its
  output.
- `api_test`'s optional libuvc functions are weak references: on macOS the linker is told they
  may be missing (`-Wl,-U,_name`).

## macOS's own drivers

There is no USB/IP client on macOS. A program can only be a USB host controller with
`IOUSBHostControllerInterface`, and that needs an entitlement Apple grants on request
(`com.apple.developer.usb.host-controller-interface`), or SIP turned off: not on CI runners.
