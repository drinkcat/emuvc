# libuvc findings from the emuvc suite

Last updated 2026-11-16. Source: CI on emuvc main `eff16b0` (after #48, #56, #59 and #62), [run 43789890692](https://github.com/drinkcat/emuvc/actions/runs/43789890692). All jobs are green and test libuvc master `7955bb1` (PR #368 merged):

- coverage: **275 passed, 0 failed, 19 XFAIL, 0 XPASS**
- ASan+UBSan: **275 passed, 0 failed, 19 XFAIL, 0 XPASS**. These are the same 19 cases: since #363 and #366, nothing fails only under ASan.
- the uvcvideo VM job passed

libuvc coverage: 96.6% of lines, 99.0% of functions, 88.1% of branches. Line coverage dropped from 97.8% because PR #368 added error paths to every generated control in `ctrl-gen.c`, and the suite doesn't reach all of them (950/996 lines).

## Status at a glance

These are all 19 XFAIL cases on main. In the uvcvideo column, "copes" means the VM job runs the same emulated device through the Linux driver and gets frames.

### Streaming and payloads

| case | bug | upstream | uvcvideo |
|---|---|---|---|
| `header-metadata-every-other` | A frame without payload header metadata reports the previous frame's: `_uvc_populate_frame()` only updates `frame->metadata` when the frame has some. | 🟡 not reported | — |
| `eof-payload-no-fid` | EOF in a header-only payload is ignored. Without an FID toggle, MJPEG frames never end. | 🟡 not reported | copes (with `UVC_QUIRK_STREAM_NO_FID`) |
| `err-payload` | ERR on one payload: libuvc drops only that payload and delivers the frame with a hole. | 🟡 not reported | copes (drops the frame) |
| `frame-overrun` | A frame longer than `dwMaxVideoFrameSize`: libuvc publishes the full buffer, then delivers the bytes past it as a frame of their own. | 🟡 not reported | copes (flags `V4L2_BUF_FLAG_ERROR`) |
| `api-still-larger` | A method 2 still larger than the video frames doesn't fit the frame buffer. | 🔴 [#256](https://github.com/libuvc/libuvc/issues/256) open | — |
| `api-bulk-stop-clear-halt` | libuvc never stops a bulk stream with CLEAR_FEATURE(ENDPOINT_HALT), so the camera keeps streaming and refuses the next commit. | 🔴 [#257](https://github.com/libuvc/libuvc/issues/257) open | copes |

### Probe/commit negotiation

| case | bug | upstream | uvcvideo |
|---|---|---|---|
| `api-max-payload-huge` | Probe reply with `dwMaxPayloadTransferSize` 0xffff0400: no alt setting fits, so libuvc can't stream. | 🟡 not reported (nearby: #276, #282, PR #320) | copes |
| `api-probe-zero-index` | Probe reply with `bFormatIndex`/`bFrameIndex` 0 (Fuji Finepix): libuvc can't stream. | 🟡 not reported | copes |
| `api-need-set-interface` | libuvc probes before any SET_INTERFACE, so the XBox Live Vision stalls. uvcvideo selects alt 0 first. | 🟡 not reported | copes |
| `api-issue-297-24fps` | `uvc_get_stream_ctrl_format_size()` truncates 10000000 / interval, so 416667 (24 fps) isn't found at 24 fps. | 🔴 [#297](https://github.com/libuvc/libuvc/issues/297) open | — |
| `api-issue-297-lifecam-show` | Same cause on a real camera: the LifeCam Show's only YUYV 640x480 interval, 666667 (15 fps), isn't found at 15 fps. | 🔴 #297, as above | — |

### Descriptors: cameras libuvc refuses or can't fully reach

| case | bug | upstream | uvcvideo |
|---|---|---|---|
| `api-desc-bcduvc-0101` | bcdUVC 0x0101: `uvc_open` fails with `UVC_ERROR_NOT_SUPPORTED`. | 🟡 not reported | copes |
| `api-desc-composite-input` | 8-byte input terminal (composite connector): the camera-terminal size check runs before the type check, so the camera is refused. | 🟡 not reported | copes |
| `api-desc-cs-after-endpoint` | Class-specific VS descriptors after the endpoint (Ecamm Pico iMage): libuvc only reads the interface's extra bytes and finds no format. | 🟡 not reported | copes |
| `api-quickcam-vendor-class` | UVC cameras with vendor-specific interface classes (QuickCam 046d:08c1-08c7, Aveo 1871:0516, Oculus 2833:0211): libuvc only knows The Imaging Source's. | 🟡 not reported | copes (binds by VID/PID) |
| `api-second-function` | libuvc only uses a camera's first video function. The Luxvisions IR function and the second camera of stereo devices are out of reach. | 🟠 asked about in #170, #302 (open), #241, #265 (closed); never filed as a bug | copes |
| `api-c930e-config-2` | The C930e with its second configuration (UVC 1.5) active: libuvc parses configuration index 0 (UVC 1.0) instead. | 🔴 [#357](https://github.com/libuvc/libuvc/issues/357) open | — |
| `api-desc-interval-count-over` | One frame descriptor's interval list overruns `bLength`, and libuvc rejects the whole camera. | ⚪ [#365](https://github.com/libuvc/libuvc/issues/365) closed as expected behaviour (uvcvideo fails too) | — |

### Lifecycle

| case | bug | upstream |
|---|---|---|
| `api-soak` | `uvc_close()` of the last device sets `kill_handler_thread` and nothing resets it. After a reopen no events are handled: streams get no data and `uvc_stop_streaming()` **hangs**. | 🔴 [#227](https://github.com/libuvc/libuvc/issues/227), [#261](https://github.com/libuvc/libuvc/issues/261) open |

**Totals:** 19 XFAIL cases:
- 6 tracked by open upstream issues: #227/#261, #256, #257, #297 (2 cases), #357
- 1 asked about only in user questions
- 1 that upstream considers correct: should become a pass case
- **11 not reported.** 10 of these are cases where uvcvideo copes.

## Fixed upstream

| finding | emuvc case | fix |
|---|---|---|
| SIGFPE with committed `dwMaxPayloadTransferSize` 0 | `zero-max-payload` (now a pass case: 192 bytes/payload fallback) | #193 → PR #340 |
| SIGFPE with `dwFrameIntervalStep` 0 | `api-issue-336-step-zero` | PR #336 |
| SIGSEGV in `uvc_print_diag` | `api-shimfail-get_device_descriptor=io/wrap` | #338 → PR #341 |
| Leak in `uvc_find_devices` | ASan `api-info` | #165 → PR #339 |
| Leak in `uvc_get_device_list` | ASan `api-shimfail-get_device_descriptor=io/*` | #342 → PR #345 |
| Status `bAttribute` unchecked | `api-status-edge` | #344 → PR #346 |
| Power mode enum used reserved values | `api-power-mode-enum` | #343 → PR #347 |
| UVC 1.5 encoding unit rejected at `uvc_open` | `api-issue-encoding-unit`, `c930e-uvc15-yuyv`, `api-c930e-uvc15` | #348 → PR #358 |
| `uvc_exit` heap-use-after-free with devices still open | `api-exit-open` | **#360 → PR #363**, new |
| `uvc_free_frame` leaks a 0-byte frame | `api-desc-zero-size/convert` | **#361 → PR #366**, new |
| Typed controls: short reply returns a byte count; missing unit dereferences NULL (first reported in #85) | `api-short-control-reply`, `api-absent-selector-unit`, `api-absent-processing-unit` | **#362 → PR #368**, new; emuvc #59 now checks every typed control |
| A 0 in a discrete interval list hides the intervals after it | `api-desc-zero-interval` | **#364 → PR #367** (maps 0 to 1, like uvcvideo), new |

emuvc work also led to these merged PRs: #351 (MJPEG in `uvc_any2bgr`), #352 (`uvc_frame_t` source), #353 (`Y8  ` GUID), #354 (ABS_FMT entries), #355 (`bNumFrameDescriptors`) and #356 (off-by-four in the frame-based frame parser).

Still open from the UVC 1.5 work: [#357](https://github.com/libuvc/libuvc/issues/357) (active configuration, the `api-c930e-config-2` case) and [#359](https://github.com/libuvc/libuvc/issues/359) (parse encoding units and expose their controls; PR #358 only skips them).

## Informational cases (`api_test -l`: rc=0 doesn't mean libuvc coped)

| config | meaning |
|---|---|
| `issue-1-probe-stall` | Every probe/commit request stalls: libuvc can't stream and has no fallback. |
| `issue-strict-probe-len` | The device rejects an unexpected probe wLength: libuvc can't stream. |
| `issue-garbage-first-frames` | Expected: truncated frames fail to convert, and streaming recovers. |
| `issue-193-zero-packet-alt`, `issue-282-payload-changes`, `issue-336-step-zero` | Same as the baseline: libuvc copes. |
| `issue-276-get-max-zero-payload` | No effect: libuvc never reads `GET_MAX(PROBE)`. |

## Open emuvc PRs

| PR | what | state |
|---|---|---|
| #49 `release-kills` | The shim kills transfers when an interface is released; adds `api-close-status-transfer` (libuvc PR #335). | CI green on `976ec7b`, but it **conflicts with main** and needs a rebase. The timeouts seen on 2026-11-15 are gone. |
| #5 `bulk-errors` | transfers mode; bulk transfer errors stall libuvc | old, not looked at here |

## Follow-ups

1. **File the 11 unreported bugs.** Start with the 10 where uvcvideo copes: `need-set-interface`, `probe-zero-index`, `max-payload-huge`, `desc-bcduvc-0101`, `desc-composite-input`, `desc-cs-after-endpoint`, `quickcam-vendor-class`, `err-payload`, `frame-overrun`, `eof-payload-no-fid`. Then `header-metadata-every-other`.
2. emuvc: make `api-desc-interval-count-over` a pass case that expects `uvc_open` to fail, as agreed on #365.
3. emuvc: rebase #49. Once libuvc PR #335 lands, `api-close-status-transfer` should XPASS.
4. Upstream: #357 and #359 are next for UVC 1.5. #227/#261 (`api-soak`) is the remaining hang.
5. emuvc: show soft counts against the baseline in the step summary, so `issue-1-probe-stall` and `issue-strict-probe-len` stay visible.
