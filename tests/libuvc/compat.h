/* Builds the test clients against libuvc forks whose API differs from upstream's.
 * Include after <libuvc/libuvc.h> (and libuvc_internal.h).
 *
 * LIBUVC_PUPIL: pupil-labs/libuvc (forked in 2017, scripts/libuvc-test.sh detects it). Several
 * entry points take an extra should_detach_kernel_driver (upstream always detaches: 1), and
 * uvc_stream_start() a bandwidth_factor (2, the fork's own default in uvc_start_streaming(): the
 * isochronous alt setting comes from an MJPEG bandwidth estimate, not from dwMaxPayloadTransferSize).
 * It lacks still images, frame metadata, uvc_wrap(), uvc_get_spec_version(),
 * uvc_stream_get_current_ctrl() and the uvc_mjpeg2* converters: the clients leave those checks out. */
#ifndef EMUVC_LIBUVC_COMPAT_H
#define EMUVC_LIBUVC_COMPAT_H

#ifdef LIBUVC_PUPIL
#define uvc_open(dev, devh) uvc_open(dev, devh, 1)
#define uvc_get_stream_ctrl_format_size(devh, ctrl, fmt, w, h, fps) \
  uvc_get_stream_ctrl_format_size(devh, ctrl, fmt, w, h, fps, 1)
#define uvc_probe_stream_ctrl(devh, ctrl) uvc_probe_stream_ctrl(devh, ctrl, 1)
#define uvc_start_streaming(devh, ctrl, cb, user, flags) uvc_start_streaming(devh, ctrl, cb, user, flags, 1)
#define uvc_start_iso_streaming(devh, ctrl, cb, user) uvc_start_iso_streaming(devh, ctrl, cb, user, 1)
#define uvc_stream_open_ctrl(devh, strmh, ctrl) uvc_stream_open_ctrl(devh, strmh, ctrl, 1)
#define uvc_stream_start(strmh, cb, user, flags) uvc_stream_start(strmh, cb, user, 2.0f, flags)
#ifdef LIBUVC_INTERNAL_H
#define uvc_claim_if(devh, idx) uvc_claim_if(devh, idx, 1)
#endif
#endif

#endif
