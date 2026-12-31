# libuvc end-to-end tests

Runs libuvc (built out of tree, never modified) against the emuvc libusb shim
(`LD_PRELOAD=target/debug/libemuvc_libusb.so`); no real USB hardware is touched.

    scripts/libuvc-test.sh [-k PATTERN] [-v]

Also on macOS, with the shim as the programs' `libusb-1.0.0.dylib` through `DYLD_LIBRARY_PATH`:
see [docs/MACOS.md](../../docs/MACOS.md).

* Tests upstream libuvc master, fetched into `target/libuvc-src` on every run (offline: the copy
  fetched last). `LIBUVC_REPO` / `LIBUVC_REF` select another repository or branch, tag or ref
  (e.g. `LIBUVC_REF=pull/336/head`); `LIBUVC_SRC=DIR` tests a local checkout as is.
  Needs cmake, a C compiler, libjpeg, libusb-1.0 headers.
* Every case has one of three expected outcomes:
  * `pass`: must work. `FAIL` is a regression, in emuvc or in libuvc.
  * `robust`: a device too broken to work, or an injected fault. libuvc may fail, but only
    cleanly. A crash, hang or sanitizer report is a `FAIL`.
  * `bug`: a known libuvc bug, with a reference (`BUG=`). The case checks the correct behaviour.
    Today it reports `XFAIL` and doesn't fail the suite. Once libuvc gets it right, it reports
    `XPASS`, and the case should become `pass`.

  The summary ends with the list of known libuvc bugs: what should be fixed in libuvc. In GitHub
  Actions, every XPASS and FAIL is also an annotation on the run and the pull request.
* `LIBUVC_TEST_MARKDOWN=FILE` appends a Markdown report: counts, failed cases, and the known
  libuvc bugs (still failing, or passing now).
* `LIBUVC_TEST_RESULTS=FILE` appends the libuvc commit and every case's outcome as tab-separated
  records. `scripts/report-diff.py BASE HEAD` compares two runs' records: CI's pull request
  comment starts with the changes against main.
* `stream_test.c` is the client: it streams, decodes the frame stamp
  (`crates/emuvc-video/src/stamp.rs`) and reports
  `RESULT frames=.. corrupt=.. gaps=.. max_gap=.. skipped=.. fps=.. meta=.. meta_bad=..` (exit 0 ok, 1 failed,
  2 setup/usage error).
  A gap is a frame lost before libuvc assembled it (device, transport, payload parsing); `skipped`
  counts frames libuvc assembled but overwrote before its callback thread ran (host scheduling,
  reported only). `frame->sequence` tells the two apart.
  `meta` counts the frames with metadata (`frame->metadata`: libuvc's copy of the payload header bytes after
  PTS/SCR). emuvc's start with the frame index, so with `--check-meta` a frame's metadata must start with
  its own (`meta_bad` counts the others).
  `--controls` exercises brightness/AE mode; `--list` lists devices; `--fps-tol PCT` checks the rate;
  `--cb-sleep MS` makes the callback slow;
  `--max-gaps N` tolerates N gaps (`--allow-gaps`: any number).
* `c930e-*` and `api-c930e` stream from the Logitech C930e model (`logitech-046d-0843`). libuvc
  only parses configuration index 0, the UVC 1.0 one, and must ignore configuration 2 (UVC 1.5,
  encoding unit, H.264). `c930e-uvc15-yuyv` and `api-c930e-uvc15` keep only the UVC 1.5
  configuration: libuvc streams YUYV from it since libuvc#358 skips the encoding unit (it rejected
  the camera, libuvc#348).
* `configs/*.toml` are emulator configs for the fault/quirk cases. `EXPECT_RC=N` makes a
  `pass` case expect exit N, for checked failures (stall-get-def: libuvc must report PIPE).
  `issue-*.toml` reproduce libuvc issues: libuvc handles some now (`pass`), some devices are
  too broken to stream (`robust`), and the rest are known bugs (`bug`).
  `desc-*.toml` patch the synthetic camera's descriptors (`[[device.patch]]`) with a few structural
  errors a fuzzer rarely produces (unknown subtype, reordering, wrong counts, a duplicate frame);
  the device keeps working from its original descriptors. `desc-validation.toml` holds one synthetic
  camera per broken length, count or descriptor order (told apart by PID, cases `desc-*`): libuvc must
  reject each with `UVC_ERROR_INVALID_DEVICE`. Other `desc-*.toml` must work (an unknown format GUID,
  compression patterns, a vendor descriptor among the VC ones, bcdUVC 0x010a, an 8-byte composite input
  terminal since libuvc#380), or are known bugs (`desc-bcduvc-0101`: a valid descriptor libuvc rejects).
  `interface-numbers-offset.toml` numbers the synthetic camera's interfaces from 2, so no number is its
  position in the configuration; `ss-still-endpoint-first.toml` lists a SuperSpeed camera's method 3 still
  endpoint before the video one. Both are libuvc bugs until libuvc PR #381.
  `desc-cs-after-endpoint` puts the VS descriptors after the bulk endpoint, where uvcvideo finds them and
  libuvc does since libuvc#371. `api-uvlook-mini` streams the camera of libuvc#371 with that layout, from its
  `lsusb -v` dump (`tests/fixtures/lsusb/issues`).
  `desc-cs-after-endpoint-ss*` put them after a SuperSpeed bulk endpoint and its companion, which both libusb
  and the kernel hand over first in the endpoint's extra bytes. uvcvideo then doesn't look there (it wants a
  CS_INTERFACE descriptor first) and refuses the camera. libuvc reads the companion's bMaxBurst as a VS
  subtype: 15, what SuperSpeed bulk cameras use, is no subtype and is skipped, so libuvc streams; 7
  (`-burst7`, a known bug) is parsed as a 6-byte VS_FRAME_MJPEG, rejected, and the camera doesn't open.
  `usbfs-*.toml` lower usbfs's memory limit in the shim (`usbfs_memory_mb`, 16 MiB by default as on
  Linux), or refuse large URBs as some Android kernels do (`usbfs_max_urb_bytes`): a submit past either
  fails with ENOMEM, as an I/O error for isochronous transfers (libusb's "submiturb failed, errno=12").
  `pts-first-only.toml` and `clock-wrap-jitter.toml` exercise payload header timestamps
  (`uvc.clock`). The first shortens the header after a frame's first payload. The second makes the
  PTS/SCR clock wrap, drift, jitter and step back. libuvc parses PTS/SCR without using them, and
  uvcvideo's hardware timestamps can't be checked over USB/IP: with `hwtimestamps=1`, even a
  well-behaved clock yields backwards buffer timestamps there.
  `probe-clock-frequency.toml` makes the probe's dwClockFrequency (UVC 1.1+, the clock of those timestamps)
  differ from the VC header's: `negotiate` expects libuvc's to be the probe's whenever the probe carries one.

## API coverage (`api_test.c`) and `scripts/libuvc-coverage.sh`

`api_test [-d VID:PID] [-n INDEX] [-m MS] [-l] [-s] [-w PATH] [-H MS] MODE...` exercises libuvc's public API
(modes: `info controls convert poll still multi status async negotiate wrap open`, or `all`;
`open` only lists, finds and opens the device, and prints the outcome for the descriptor cases, with
the active configuration and the bcdUVC libuvc parsed; with `-x` it leaves the device open for
`uvc_exit()` to close; `absent`, not part of `all`, calls every typed
control (getters and setters) of the units the device lacks, which must all fail; `soak`, not part of `all` either,
opens, streams, stops and closes 20 times in one context; `pair`, explicit too, opens two cameras in one context and closes
the first while the second streams, which must keep delivering frames (`configs/pair.toml`); `stillbig`, explicit too, triggers a method 2
still larger than the video frames, which must arrive whole; `restream`, explicit too, opens a stream at the
smallest uncompressed frame size, then gives it the largest with `uvc_stream_ctrl()` and back, and polls whole frames of
each size (libuvc PR #385: the frame buffers must follow; it checks their size before each restart, so that
libuvc fails cleanly instead of overflowing them; polls without a frame are skipped); `repoll`, explicit too, stops a
polled stream and starts it again, and every poll must return a frame (libuvc restarts the frame sequence at 1, but
compares it with the previous run's); `midstop`, explicit too, stops the largest uncompressed stream after
varied delays, which land in the middle of a frame, and starts it again: the callback must only receive whole frames
(libuvc PR #392: libuvc kept the half frame and continued it, or handed it out); `lost` and `lostcb`, explicit too, stream from a camera that is unplugged mid-stream
(`configs/unplug.toml`, with `-d 1209:0002`) and check that libuvc tells the application (libuvc#141, libuvc PR #396):
`lost` polls, and once the frames before the unplug were returned, every poll must return `UVC_ERROR_IO`, also
without waiting and when blocking; `lostcb` starts the stream with `UVC_STREAM_NOTIFY_LOSS`, and the callback must
get one NULL frame after the frames and nothing after it (a libuvc without the flag fails it); both then stop and
close the stream; `rate`, explicit too, polls for 3 s at the
camera's rate with an instant consumer and allows 2% of libuvc's frames not handed over, on the real-time
clock; `wraptwice`, explicit too, calls `uvc_wrap()` twice on one descriptor of the device node `-w PATH`, which only means
something through the kernel's usbfs: the USB/IP VM test runs it; `transfers`, explicit too, streams 90 frames while
counting libuvc's transfers in flight (`strmh->transfers[]`), none of which may be lost:
`configs/bulk-transfer-errors.toml` (case `api-transfers-bulk-errors`) shows libuvc dropping one on each
`LIBUSB_TRANSFER_ERROR` until none is left and the stream stops). It discovers
what the device offers through libuvc itself (formats, units, extension units, still
patterns, streaming interfaces), so richer emulated devices raise coverage without code
changes. Calls a device cannot serve are counted as "soft"; failures are crashes/hangs
(45 s SIGALRM watchdog), inconsistent data, or an API accepting what it must reject.
`controls` also holds the device to the spec rules it advertises. For each single-value camera terminal
and processing unit control it checks GET_INFO and the STALL with the right Request Error Code:
out of range (0x04) outside GET_MIN/GET_MAX, invalid value within range (0x08) off the GET_RES
grid, and wrong state (0x02) while an auto mode disables the control. It also checks that auto
switches (focus, white balance, hue, contrast, every AE mode in GET_RES) disable and re-enable
their manual controls. With the auto modes off, the typed setters (`uvc_set_exposure_abs`, ...) must
accept the current value of their control. Typed getters must return 0 or a negative error code
for GET_CUR/MIN/MAX/RES/DEF, never a byte count, even with `-l` (a short reply must not look like neither). Extension unit controls must honour GET_INFO: without D0 or D1, GET_CUR or
SET_CUR STALLs with "invalid request". A SET_CUR whose length isn't GET_LEN must also STALL.
`configs/synthetic-xu.toml` reshapes them with `[[device.control]]`. The VC power mode control, if
present, accepts mode 0, accepts mode 1 only when D4 says it is supported, rejects reserved modes
and keeps its read-only bits. `negotiate` also checks the probe control's requests (UVC 1.5 table 4-76): GET_INFO is 0x03, GET_LEN a
probe length (26, 34 or 48), GET_MIN/MAX/DEF/RES answer, and the negotiated frame interval lies within
GET_MIN and GET_MAX. From a ctrl full of leftovers (0xa5 bytes), `uvc_get_stream_ctrl_format_size()` must
neither send them in SET_CUR(PROBE) (the emulated camera echoes wKeyFrameRate, wPFrameRate, wCompQuality and
wCompWindowSize) nor return them as negotiated. `leftovers`, explicit, runs only this check, for devices
that fail probe requests (`configs/probe-*-stall.toml`), whose other `negotiate` checks would fail too. `negclose`, explicit, negotiates without streaming and closes (libuvc#389): `uvc_close()` must release the streaming interface that negotiation claimed, before the control interface, or the kernel driver doesn't get the camera back, which the shim reports ("camera not given back"); with `-H MS` it stays MS ms after the close, for another program to check the camera then. `claimbusy`, explicit, with `EMUVC_LIBUSB_FAIL=claim_interface=busy@2`: the claim of the streaming interface fails, and `uvc_get_stream_ctrl_format_size()` must return Busy, then succeed once the claim does. `framedesc`, explicit, needs libuvc#384's `uvc_get_stream_ctrl_frame_desc()`, which negotiates a frame descriptor at an interval in 100 ns units: every descriptor at each interval it offers (a range: its ends and a step in) must negotiate to its own indices and that interval, 0 to its default, and an interval it doesn't offer (unlisted, outside the range, between steps) must be refused; then it streams a descriptor that repeats an earlier size of its format (`configs/frame-desc-same-size.toml`), which `uvc_get_stream_ctrl_format_size()` can't reach, else the last of the first format, at its last interval. `still` checks that a method 2 trigger yields exactly one frame of the
still size before video frames resume.
`autoupdate`, explicit, switches each automatic mode on in turn (AE, auto focus, auto white balance, auto hue,
auto contrast), the others off, when the control it drives is autoupdate (GET_INFO D3). The camera must
report that control's changes with Control Change interrupts, and libuvc must hand them to the status
callback with the control's size; once the mode is off, the changes stop, and the last one reported is the
control's value (`configs/auto-drift.toml`: the synthetic camera's auto modes move their controls every 100 ms).
`async` sets every asynchronous camera terminal or processing unit control (GET_INFO D4) and
expects the UVC 1.5 2.4.4 flow. The SET_CUR is accepted at once, and GET_CUR/SET_CUR on that
control STALL with "not ready" until the Control Change interrupt arrives. That interrupt carries
either the new value or a failure code. `configs/synthetic-async.toml` makes brightness slow and
contrast fail (`[[device.control]]`). `configs/status-edge.toml` sends malformed and reserved
status packets, then well-formed ones that must still reach the callbacks.
`-l` (lenient) counts failed expectations as soft, for fault-injection configs. `-s` (short
replies) requires every typed control to fail, for configs whose control replies are all short
(`configs/short-control-replies.toml`). Each mode prints `RESULT mode=.. ok=.. soft=.. fail=..`.
Cases: `api-*` in `libuvc-test.sh`.

    scripts/libuvc-coverage.sh [--functions] [--uncovered FILE.c] [--markdown FILE] [--results FILE] [--html DIR] [-k PATTERN] [-v]

builds an instrumented libuvc (`target/libuvc-cov`), clears stale `.gcda`, runs the suite
and prints the gcov summary (`scripts/gcov-summary.py`), also when the suite fails; the exit
status is the suite's. `--markdown FILE` appends the suite report and the coverage table (CI
uses the job summary), `--results FILE` the suite's and the coverage numbers as records (see
`LIBUVC_TEST_RESULTS`), `--html DIR` writes annotated sources with gcovr.

`api_test` includes libuvc's internal header (stream interfaces, claim, probe helpers) so it
needs the libuvc source tree, as `libuvc-test.sh` already does.

## Sanitizers (`scripts/libuvc-asan.sh`)

    scripts/libuvc-asan.sh [-k PATTERN] [-v]

runs the same suite with libuvc and the test programs built with ASan and UBSan
(`target/libuvc-asan`). The Rust shim is not instrumented, and libasan is preloaded ahead of
it. A sanitizer report, leaks included, makes a case exit 86, which fails it whatever its
expected outcome (unless `BUG_CRASH=1` marks a known bug as such a crash). This is a separate build from the coverage one. Both sets of flags work together,
but a case stopped by a sanitizer never writes its `.gcda`, and the ASan slowdown does not
belong in the coverage run. Leak stacks stop at the shim's frames unless
`ASAN_OPTIONS=fast_unwind_on_malloc=0` is set.
