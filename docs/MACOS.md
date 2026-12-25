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

## USB/IP: macOS's own drivers and the real libusb (experimental)

macOS has no USB/IP client of its own. [usbip-macos](https://github.com/karstx/usbip-macos) is
one: it runs a USB host controller in a process with `IOUSBHostControllerInterface`, which needs
an entitlement Apple grants (`com.apple.developer.usb.host-controller-interface`). Its signed
release carries it, so it runs on a stock Mac as root, SIP on.

`scripts/macos-usbip-test.sh` serves two cameras with `emuvc usbip`, attaches them with
usbip-macos and checks that macOS enumerates them, then runs libuvc through Homebrew's libusb,
without root and as root. The `macos-usbip` CI job runs it with a pinned, checksummed release;
it may fail without failing the workflow while we learn what works on a runner.

- usbip-macos has no isochronous transfers (a limit of `IOUSBHostControllerInterface`, says its
  README): only the bulk synthetic camera streams; the isochronous Luxvisions is for enumeration
  and controls.
- macOS's camera driver holds UVC interfaces. libusb detaches it only for root (or the
  `com.apple.vm.device-access` entitlement), and libuvc's `uvc_open` gives up when the detach
  fails.

### AVFoundation

The same script also streams through macOS's own camera stack: `tests/macos/avf_capture.swift`
(built with `swiftc` from Xcode's command line tools) captures with AVFoundation and reads each
frame's stamp, so frames are checked as `stream_test` checks them, from the same luma decoding.

- The camera permission (TCC) is asked of the user in a dialog, which a runner has nobody to
  answer: AVFoundation then streams nothing. The runner's provisioning lets root write the TCC
  databases, so the script grants `kTCCServiceCamera` to the tool and every process above it
  (`bash`, `Runner.Worker`...): only on a throwaway Mac. A command line tool also needs an
  embedded `Info.plist` with `NSCameraUsageDescription`, or macOS kills it when it asks.
- AVFoundation names formats by what it delivers, not by the camera's format: YUYV is `'yuvs'`,
  NV12 and MJPEG (which macOS decodes) are both `'420v'`, so a camera with MJPEG alone (`1-3`)
  tells them apart. emuvc's H.264 is listed as `'2vuy'` and streams nothing: its frames carry a
  stamp, not a picture.
- AVFoundation runs as the user; libuvc, which must detach macOS's driver, runs as root after it.
- Frames come in bursts over USB/IP, and a stream's start can stutter: the tool skips 10 frames,
  then allows two missing stamps in a row, as `stream_test --max-gaps 2` does. The first stream
  after macOS enumerates the camera also loses 5 to 8 frames around the tenth, so it is a warm-up
  that decides nothing.
- After libuvc's root streams the script captures again: libuvc detached macOS's driver, and
  closing the camera must give it back.
- Then libuvc negotiates as root without streaming, and closes (libuvc#389): AVFoundation captures
  while libuvc's process lives on after the close, and once it exits. libusb captures the whole
  device at the first detach and gives it back after as many reattaches; until libuvc#389,
  `uvc_close()` released only the control interface, one reattach short. Info only for now.
