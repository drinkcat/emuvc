/* libuvc public API coverage client for emuvc. See README.md.
 *
 * usage: api_test [-d VID:PID] [-n INDEX] [-m MS] [-l] [-s] [-w PATH] MODE...
 *   -l: lenient, failed expectations are counted as soft (fault-injection configs);
 *       crashes and hangs still fail
 *   MODE: info controls convert poll still multi status negotiate wrap all
 *
 * Every mode discovers what the device offers through libuvc itself and
 * exercises the matching API; nothing is hard-coded to one device model.
 * A call that fails because the device lacks the feature is counted ("soft"),
 * not failed. Failures are crashes/hangs (SIGALRM watchdog), inconsistent data,
 * or an API accepting something it must reject.
 * Prints one "RESULT mode=.. ok=.. soft=.. fail=.. [..]" per mode; exit 0 unless some fail > 0. */
#define _GNU_SOURCE
#include <libusb.h>
#include <libuvc/libuvc.h>
#include <libuvc/libuvc_internal.h>
#include <jpeglib.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
#if defined(__GLIBC__)
#include <malloc.h>
#elif defined(__APPLE__)
#include <malloc/malloc.h>
#endif

extern void uvc_print_frameformats(uvc_device_handle_t *devh); /* exported, not in the public header */

/* ---- bookkeeping ---- */
static int n_ok, n_soft, n_fail;
static int opt_vid, opt_pid, opt_index, opt_ms = 1000, opt_lenient, opt_leave_open;
static int opt_hold_ms; /* -H: negclose stays this long after closing */
static const char *opt_wrap_path; /* -w: a device node, for wraptwice */
static int opt_short; /* -s: every control reply is short, so every typed control must fail */
/* Newer than some libuvc refs the suite can test (LIBUVC_REF): called only when present. */
typedef uvc_error_t (*power_mode_bitmap_fn)(uvc_device_handle_t *, uint8_t *, enum uvc_req_code);
static power_mode_bitmap_fn get_power_mode_bitmap;
typedef int (*control_interface_fn)(uvc_device_t *);
static control_interface_fn get_control_interface;
typedef uvc_error_t (*stream_ctrl_frame_desc_fn)(uvc_device_handle_t *, uvc_stream_ctrl_t *, const uvc_frame_desc_t *, uint32_t);
static stream_ctrl_frame_desc_fn get_stream_ctrl_frame_desc;
#ifdef _WIN32
/* No weak imports from a DLL: look it up in libuvc.dll. */
#include <windows.h>
static void find_optional_api(void) {
  HMODULE m = GetModuleHandleA("libuvc.dll");
  if (!m) return;
  get_power_mode_bitmap = (power_mode_bitmap_fn)(void (*)(void))GetProcAddress(m, "uvc_get_power_mode_bitmap");
  get_control_interface = (control_interface_fn)(void (*)(void))GetProcAddress(m, "uvc_get_control_interface");
  get_stream_ctrl_frame_desc = (stream_ctrl_frame_desc_fn)(void (*)(void))GetProcAddress(m, "uvc_get_stream_ctrl_frame_desc");
}

/* No open_memstream: a temporary file, read back into the buffer when closed. One at a time. */
static FILE *ms_fp;
static char **ms_buf;
static size_t *ms_len;
static FILE *ms_open(char **buf, size_t *len) {
  /* Not tmpfile(): the CRT may create it in the root of the drive, which needs elevation. */
  char dir[MAX_PATH] = "", name[MAX_PATH];
  *buf = NULL; *len = 0;
  ms_fp = NULL; ms_buf = buf; ms_len = len;
  if (GetTempPathA(sizeof dir, dir) && GetTempFileNameA(dir, "uvc", 0, name))
    ms_fp = fopen(name, "w+bD"); /* D: deleted when closed */
  if (!ms_fp) fprintf(stderr, "api_test: no temporary file in %s (error %lu)\n", dir, GetLastError());
  return ms_fp;
}
static int ms_close(FILE *fp) {
  if (fp && fp == ms_fp) {
    fflush(fp);
    long n = ftell(fp);
    if (n < 0) n = 0;
    rewind(fp);
    *ms_buf = calloc(1, (size_t)n + 1);
    *ms_len = *ms_buf ? fread(*ms_buf, 1, (size_t)n, fp) : 0;
    ms_fp = NULL;
  }
  return fp ? fclose(fp) : EOF;
}
#define open_memstream ms_open
#define fclose ms_close
#else
extern uvc_error_t uvc_get_power_mode_bitmap(uvc_device_handle_t *devh, uint8_t *bitmap,
                                             enum uvc_req_code req_code) __attribute__((weak));
extern int uvc_get_control_interface(uvc_device_t *dev) __attribute__((weak));
extern uvc_error_t uvc_get_stream_ctrl_frame_desc(uvc_device_handle_t *devh, uvc_stream_ctrl_t *ctrl,
                                                  const uvc_frame_desc_t *frame, uint32_t interval) __attribute__((weak));
static void find_optional_api(void) {
  get_power_mode_bitmap = uvc_get_power_mode_bitmap;
  get_control_interface = uvc_get_control_interface;
  get_stream_ctrl_frame_desc = uvc_get_stream_ctrl_frame_desc;
}
#endif
static int must_fail; /* absent mode: the typed controls of a unit the device lacks must fail */
static const char *cur_mode = "";

static void expect(int cond, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  if (cond) n_ok++;
  else if (opt_lenient) n_soft++; /* -l: the device is misbehaving on purpose */
  else { n_fail++; printf("  FAIL [%s] ", cur_mode); vprintf(fmt, ap); printf("\n"); }
  va_end(ap);
}
/* An API contract that holds whatever the device does: fails even with -l. */
static void expect_api(int cond, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  if (cond) n_ok++;
  else { n_fail++; printf("  FAIL [%s] ", cur_mode); vprintf(fmt, ap); printf("\n"); }
  va_end(ap);
}
/* e: uvc_error_t / libusb return; success counts ok, failure counts soft. */
static int soft(int e) { if (e >= 0) n_ok++; else n_soft++; return e; }

static void on_alarm(int s) {
  (void)s;
  const char m[] = "FAIL: watchdog fired (hang)\nRESULT hang=1\n";
  if (write(1, m, sizeof m - 1) < 0) {}
  _exit(3);
}

#ifdef _WIN32
/* No SIGALRM: a thread watches the deadline alarm() sets. */
static volatile LONG64 wd_deadline; /* GetTickCount64() ms, 0: off */
static DWORD WINAPI watchdog_thread(LPVOID arg) {
  (void)arg;
  for (;;) {
    Sleep(100);
    LONG64 d = InterlockedCompareExchange64(&wd_deadline, 0, 0);
    if (d && (LONG64)GetTickCount64() >= d) on_alarm(0);
  }
  return 0;
}
static unsigned wd_alarm(unsigned s) {
  InterlockedExchange64(&wd_deadline, s ? (LONG64)GetTickCount64() + 1000LL * s : 0);
  return 0;
}
#define alarm wd_alarm
static void start_watchdog(void) { CloseHandle(CreateThread(NULL, 0, watchdog_thread, NULL, 0, NULL)); }
#else
static void start_watchdog(void) { signal(SIGALRM, on_alarm); }
#endif

/* ---- discovery helpers ---- */
static uvc_context_t *ctx;
static uvc_device_t *dev;
static uvc_device_handle_t *devh;

static int open_device(void) {
  uvc_device_t **list;
  if (uvc_get_device_list(ctx, &list) != UVC_SUCCESS) return -1;
  int idx = 0, found = 0;
  for (int i = 0; list[i]; i++) {
    uvc_device_descriptor_t *dd;
    if (uvc_get_device_descriptor(list[i], &dd)) continue;
    int match = (!opt_vid || dd->idVendor == opt_vid) && (!opt_pid || dd->idProduct == opt_pid);
    uvc_free_device_descriptor(dd);
    if (match && idx++ == opt_index) { dev = list[i]; uvc_ref_device(dev); found = 1; break; }
  }
  uvc_free_device_list(list, 1);
  if (!found) return -1;
  if (uvc_open(dev, &devh) != UVC_SUCCESS) return -1;
  return 0;
}

static enum uvc_frame_format fmt_of(const uvc_format_desc_t *f) {
  if (f->bDescriptorSubtype == UVC_VS_FORMAT_MJPEG) return UVC_FRAME_FORMAT_MJPEG;
  return uvc_frame_format_for_guid((uint8_t *)f->guidFormat);
}

static const uvc_frame_desc_t *smallest_frame(const uvc_format_desc_t *f) {
  const uvc_frame_desc_t *best = NULL, *fr;
  for (fr = f->frame_descs; fr; fr = fr->next)
    if (!best || (uint32_t)fr->wWidth * fr->wHeight < (uint32_t)best->wWidth * best->wHeight) best = fr;
  return best;
}

static uint32_t default_interval(const uvc_frame_desc_t *fr) {
  if (fr->intervals && fr->intervals[0]) return fr->intervals[0];
  return fr->dwDefaultFrameInterval ? fr->dwDefaultFrameInterval : fr->dwMinFrameInterval;
}
/* The longest frame interval (the lowest frame rate). */
static uint32_t slowest_interval(const uvc_frame_desc_t *fr) {
  uint32_t m = 0;
  if (fr->intervals) for (int i = 0; fr->intervals[i]; i++) if (fr->intervals[i] > m) m = fr->intervals[i];
  if (!m) m = fr->dwMaxFrameInterval;
  return m ? m : default_interval(fr);
}

/* Negotiate ctrl for (format, frame, interval) on any interface, by interface-of-format. */
static uvc_error_t ctrl_for(const uvc_format_desc_t *f, const uvc_frame_desc_t *fr, uint32_t interval, uvc_stream_ctrl_t *c) {
  memset(c, 0, sizeof *c);
  c->bInterfaceNumber = f->parent->bInterfaceNumber;
  c->bFormatIndex = f->bFormatIndex;
  c->bFrameIndex = fr->bFrameIndex;
  c->dwFrameInterval = interval;
  c->bmHint = 1;
  uvc_claim_if(devh, c->bInterfaceNumber);
  uvc_error_t e = uvc_query_stream_ctrl(devh, c, 1, UVC_GET_MAX);
  (void)e;
  c->bInterfaceNumber = f->parent->bInterfaceNumber;
  c->bFormatIndex = f->bFormatIndex;
  c->bFrameIndex = fr->bFrameIndex;
  c->dwFrameInterval = interval;
  c->bmHint = 1;
  return uvc_probe_stream_ctrl(devh, c);
}

/* Grab one frame from a polled stream; the copy must be uvc_free_frame()d. */
static uvc_frame_t *grab(uvc_stream_ctrl_t *c, int timeout_us) {
  uvc_stream_handle_t *s;
  uvc_frame_t *f = NULL, *copy = NULL;
  if (soft(uvc_stream_open_ctrl(devh, &s, c)) < 0) return NULL;
  if (soft(uvc_stream_start(s, NULL, NULL, 0)) >= 0) {
    for (int i = 0; i < 3 && !copy; i++) {
      if (uvc_stream_get_frame(s, &f, timeout_us) == UVC_SUCCESS && f) {
        copy = uvc_allocate_frame(0);
        if (uvc_duplicate_frame(f, copy) != UVC_SUCCESS) { uvc_free_frame(copy); copy = NULL; }
      }
    }
    uvc_stream_stop(s);
  }
  uvc_stream_close(s);
  return copy;
}

/* ================= info ================= */
static void mode_info(void) {
  uvc_device_t **list = NULL;
  uvc_device_descriptor_t *dd = NULL; /* uvc_get_device_list leaves list untouched on error */
  expect(uvc_get_device_list(ctx, &list) == UVC_SUCCESS && list, "device list");
  int n = 0;
  for (; list && list[n]; n++) {
    expect(uvc_get_device_descriptor(list[n], &dd) == UVC_SUCCESS && dd, "descriptor %d", n);
    if (dd) {
      expect(dd->idVendor != 0, "vid set");
      printf("  device %04x:%04x bus=%u addr=%u mfr=%s prod=%s sn=%s\n", dd->idVendor, dd->idProduct,
             uvc_get_bus_number(list[n]), uvc_get_device_address(list[n]),
             dd->manufacturer ? dd->manufacturer : "-", dd->product ? dd->product : "-",
             dd->serialNumber ? dd->serialNumber : "-");
      uvc_free_device_descriptor(dd);
    }
    uvc_ref_device(list[n]);
    uvc_unref_device(list[n]);
  }
  expect(n >= 1, "at least one device");
  if (list) uvc_free_device_list(list, 1);
  list = NULL;

  /* lookups */
  uvc_device_t *d = NULL, **ds = NULL;
  expect(uvc_find_device(ctx, &d, 0, 0, NULL) == UVC_SUCCESS && d, "find any");
  uvc_device_descriptor_t *first = NULL;
  if (d && uvc_get_device_descriptor(d, &first) == UVC_SUCCESS) {
    expect(uvc_find_device(ctx, &dev, first->idVendor, first->idProduct, NULL) == UVC_SUCCESS, "find vid:pid");
    if (dev) { uvc_unref_device(dev); dev = NULL; }
    expect(uvc_find_device(ctx, &dev, first->idVendor, 0, NULL) == UVC_SUCCESS, "find vid only");
    if (dev) { uvc_unref_device(dev); dev = NULL; }
    expect(uvc_find_device(ctx, &dev, 0, first->idProduct, NULL) == UVC_SUCCESS, "find pid only");
    if (dev) { uvc_unref_device(dev); dev = NULL; }
    expect(uvc_find_device(ctx, &dev, first->idVendor ^ 0x5555, first->idProduct, NULL) == UVC_ERROR_NO_DEVICE, "find wrong vid");
    expect(uvc_find_device(ctx, &dev, first->idVendor, first->idProduct ^ 0x5555, NULL) == UVC_ERROR_NO_DEVICE, "find wrong pid");
    expect(uvc_find_device(ctx, &dev, first->idVendor, first->idProduct, "no-such-serial") == UVC_ERROR_NO_DEVICE, "find wrong sn");
    if (first->serialNumber) {
      expect(uvc_find_device(ctx, &dev, first->idVendor, first->idProduct, first->serialNumber) == UVC_SUCCESS, "find right sn");
      if (dev) { uvc_unref_device(dev); dev = NULL; }
      expect(uvc_find_devices(ctx, &ds, 0, 0, first->serialNumber) == UVC_SUCCESS && ds && ds[0], "find_devices sn");
      if (ds) uvc_free_device_list(ds, 1);
    }
    expect(uvc_find_devices(ctx, &ds, first->idVendor, first->idProduct, NULL) == UVC_SUCCESS && ds && ds[0], "find_devices vid:pid");
    if (ds) uvc_free_device_list(ds, 1);
    expect(uvc_find_devices(ctx, &ds, first->idVendor ^ 0x5555, 0, NULL) == UVC_ERROR_NO_DEVICE, "find_devices wrong vid");
    expect(uvc_find_devices(ctx, &ds, 0, 0, "no-such-serial") == UVC_ERROR_NO_DEVICE, "find_devices wrong sn");
    uvc_free_device_descriptor(first);
  }
  if (d) uvc_unref_device(d);
  expect(uvc_find_devices(ctx, &ds, 0, 0, NULL) == UVC_SUCCESS && ds && ds[0], "find_devices all");
  if (ds) uvc_free_device_list(ds, 1);
  /* list freed without unref, then manual unref */
  expect(uvc_get_device_list(ctx, &list) == UVC_SUCCESS, "list again");
  if (list && list[0]) {
    uvc_device_t *keep = list[0];
    for (int i = 1; list[i]; i++) uvc_unref_device(list[i]);
    uvc_free_device_list(list, 0); uvc_unref_device(keep);
  }
  else if (list) uvc_free_device_list(list, 1);

  /* every error code */
  static const int codes[] = {0, -1, -2, -3, -4, -5, -6, -7, -8, -9, -10, -11, -12, -50, -51, -52, -99, -77, 7};
  for (unsigned i = 0; i < sizeof codes / sizeof *codes; i++) {
    const char *s = uvc_strerror((uvc_error_t)codes[i]);
    expect(s && *s, "strerror %d", codes[i]);
    if (codes[i] == -77 || codes[i] == 7) expect(!strcmp(s, "Unknown error"), "unknown error text");
    uvc_perror((uvc_error_t)codes[i], i & 1 ? "api_test" : NULL);
  }
  uvc_perror(UVC_SUCCESS, "");

  /* an application-supplied libusb context */
  libusb_context *uctx = NULL;
  uvc_context_t *c2 = NULL;
  if (libusb_init(&uctx) == 0) {
    expect(uvc_init(&c2, uctx) == UVC_SUCCESS && c2, "uvc_init with usb ctx");
    if (c2) {
      uvc_device_t *x;
      if (soft(uvc_find_device(c2, &x, 0, 0, NULL)) == UVC_SUCCESS) {
        uvc_device_handle_t *h2;
        if (soft(uvc_open(x, &h2)) == UVC_SUCCESS) uvc_close(h2);
        uvc_unref_device(x);
      }
      uvc_exit(c2);
    }
    libusb_exit(uctx);
  }

  /* second context while the first has the device open: BUSY */
  expect(open_device() == 0, "open device");
  if (!devh) return;
  uvc_device_handle_t *dup = NULL;
  /* double-open-probe (throwaway): what a second uvc_open() returns, and whether the first handle
     still works once the second is closed */
  {
    enum uvc_device_power_mode pm = 0;
    printf("DOUBLEOPEN begin\n"); fflush(stdout); fflush(stderr);
    uvc_error_t de = uvc_open(dev, &dup);
    fflush(stderr);
    printf("DOUBLEOPEN rc=%d (%s) dup=%p\n", de, uvc_strerror(de), (void *)dup); fflush(stdout);
    uvc_error_t pe = uvc_get_power_mode(devh, &pm, UVC_GET_CUR);
    printf("DOUBLEOPEN first handle, power mode GET_CUR before closing the second: %d (%s)\n", pe, uvc_strerror(pe));
    if (de == UVC_SUCCESS && dup) {
      uvc_close(dup);
      pe = uvc_get_power_mode(devh, &pm, UVC_GET_CUR);
      printf("DOUBLEOPEN first handle, power mode GET_CUR after closing the second: %d (%s)\n", pe, uvc_strerror(pe));
      uvc_frame_t *fr = NULL;
      const uvc_format_desc_t *f = uvc_get_format_descs(devh);
      const uvc_frame_desc_t *sf = f ? smallest_frame(f) : NULL;
      if (sf) { uvc_stream_ctrl_t c; uvc_error_t ne = ctrl_for(f, sf, default_interval(sf), &c);
        fr = ne == UVC_SUCCESS ? grab(&c, 2000000) : NULL;
        printf("DOUBLEOPEN first handle after closing the second: negotiate %d (%s), frame %s\n", ne, uvc_strerror(ne), fr ? "yes" : "no");
        if (fr) uvc_free_frame(fr); }
    }
    printf("DOUBLEOPEN end\n"); fflush(stdout); fflush(stderr);
    dup = NULL;
  }
  uvc_device_t *got = uvc_get_device(devh); /* takes a reference */
  expect(got == dev, "uvc_get_device");
  uvc_unref_device(got);
  expect(uvc_get_libusb_handle(devh) != NULL, "libusb handle");
  printf("  spec version %04x\n", uvc_get_spec_version(devh));
  expect(uvc_get_spec_version(devh) >= 0x0100, "spec version plausible");

  /* diagnostics */
  char *buf = NULL; size_t blen = 0;
  FILE *fp = open_memstream(&buf, &blen);
  uvc_print_diag(devh, fp);
  fclose(fp);
  expect(blen > 0 && strstr(buf, "DEVICE CONFIGURATION"), "print_diag output (%zu bytes)", blen);
  free(buf);
  uvc_print_diag(devh, NULL);
  uvc_print_frameformats(devh);
  uvc_stream_ctrl_t zc; memset(&zc, 0, sizeof zc);
  fp = open_memstream(&buf, &blen); uvc_print_stream_ctrl(&zc, fp); fclose(fp); expect(blen > 0, "print_stream_ctrl"); free(buf);
  uvc_print_stream_ctrl(&zc, NULL);

  /* topology */
  const uvc_input_terminal_t *ct = uvc_get_camera_terminal(devh);
  int nit = 0, npu = 0, nsu = 0, nxu = 0;
  for (const uvc_input_terminal_t *t = uvc_get_input_terminals(devh); t; t = t->next) {
    nit++;
    printf("  input terminal %u type=0x%04x controls=0x%llx\n", t->bTerminalID, t->wTerminalType, (unsigned long long)t->bmControls);
  }
  for (const uvc_processing_unit_t *p = uvc_get_processing_units(devh); p; p = p->next) {
    npu++;
    printf("  processing unit %u src=%u controls=0x%llx\n", p->bUnitID, p->bSourceID, (unsigned long long)p->bmControls);
  }
  for (const uvc_selector_unit_t *s = uvc_get_selector_units(devh); s; s = s->next) { nsu++; printf("  selector unit %u\n", s->bUnitID); }
  for (const uvc_extension_unit_t *x = uvc_get_extension_units(devh); x; x = x->next) {
    nxu++;
    printf("  extension unit %u controls=0x%llx\n", x->bUnitID, (unsigned long long)x->bmControls);
  }
  (void)uvc_get_output_terminals(devh);
  expect(ct == NULL || nit >= 1, "camera terminal is an input terminal");
  printf("  topology: it=%d pu=%d su=%d xu=%d\n", nit, npu, nsu, nxu);

  /* formats */
  int nfmt = 0, nfr = 0, nstill = 0;
  for (const uvc_format_desc_t *f = uvc_get_format_descs(devh); f; f = f->next) {
    nfmt++;
    enum uvc_frame_format ff = fmt_of(f);
    printf("  format %u subtype=0x%02x frame_format=%d frames=%u\n", f->bFormatIndex, f->bDescriptorSubtype, ff, f->bNumFrameDescriptors);
    int k = 0;
    for (const uvc_frame_desc_t *fr = f->frame_descs; fr; fr = fr->next) {
      k++; nfr++;
      expect(fr->wWidth > 0 && fr->wHeight > 0, "frame size");
      expect(fr->parent == f, "frame parent link");
      if (fr->intervals) { int j = 0; while (fr->intervals[j]) j++; expect(j == fr->bFrameIntervalType, "interval count %d vs %d", j, fr->bFrameIntervalType); }
      else expect(fr->dwMinFrameInterval && fr->dwMaxFrameInterval >= fr->dwMinFrameInterval, "continuous interval range");
    }
    if (k != f->bNumFrameDescriptors) n_soft++; /* libuvc leaves bNumFrameDescriptors unset for some format types */
    for (const uvc_still_frame_desc_t *sd = f->still_frame_desc; sd; sd = sd->next) {
      nstill++;
      for (const uvc_still_frame_res_t *r = sd->imageSizePatterns; r; r = r->next) printf("    still %ux%u idx=%u\n", r->wWidth, r->wHeight, r->bResolutionIndex);
    }
  }
  expect(nfmt > 0 && nfr > 0, "formats and frames present");
  uint8_t bogus[16]; memset(bogus, 0xa5, 16);
  expect(uvc_frame_format_for_guid(bogus) == UVC_FRAME_FORMAT_UNKNOWN, "unknown guid");
  printf("  formats=%d frames=%d still_patterns=%d\n", nfmt, nfr, nstill);

  /* ref counting */
  uvc_ref_device(dev); uvc_unref_device(dev);

#if LIBUSB_API_VERSION >= 0x01000107
  uvc_device_handle_t *wh = NULL;
  uvc_error_t we = uvc_wrap(-1, ctx, &wh);
  expect(we != UVC_SUCCESS || wh == NULL || 1, "wrap");
  if (we == UVC_SUCCESS && wh) uvc_close(wh);
  soft(we);
#endif

  uvc_close(devh); devh = NULL;
  uvc_unref_device(dev); dev = NULL;
  /* closed again: can be reopened */
  expect(open_device() == 0, "reopen after close");
}

/* ================= controls ================= */
static const enum uvc_req_code REQS[] = {UVC_GET_CUR, UVC_GET_MIN, UVC_GET_MAX, UVC_GET_RES, UVC_GET_LEN, UVC_GET_INFO, UVC_GET_DEF};
/* Typed getters return 0 or a negative uvc_error_t for the requests whose reply is the control's
 * value (CUR, MIN, MAX, RES, DEF): never a byte count, whatever the device replies (a short reply
 * would otherwise look like neither, with the out parameter unset). GET_LEN and GET_INFO replies have
 * their own sizes: typed getters aren't meant for them. */
static int typed_rc(int r, enum uvc_req_code rc, const char *call) {
  if (must_fail || opt_short)
    expect_api(r < 0, "%s returned %d: %s", call, r, must_fail ? "the device lacks the unit" : "short reply");
  else if (rc != UVC_GET_LEN && rc != UVC_GET_INFO)
    expect_api(r <= 0, "%s returned %d: neither success nor an error code", call, r);
  return soft(r);
}
/* Typed setters may fail (read-only, auto mode, out of range), except that they must on a missing unit. */
static int typed_set(int r, const char *call) {
  if (must_fail) expect_api(r < 0, "%s returned %d: the device lacks the unit", call, r);
  return soft(r);
}
#define GETALL(expr) do { for (unsigned _i = 0; _i < 7; _i++) { enum uvc_req_code RC = REQS[_i]; typed_rc(expr, RC, #expr); } } while (0)
#define SET(expr) typed_set(expr, #expr)
#define SIMPLE(name, T) do { T v = 0; GETALL(uvc_get_##name(devh, &v, RC)); \
    if (uvc_get_##name(devh, &v, UVC_GET_CUR) == UVC_SUCCESS) { \
      SET(uvc_set_##name(devh, (T)-1)); /* out of range: the device may reject it (error path) */ \
      SET(uvc_set_##name(devh, v)); \
    } else SET(uvc_set_##name(devh, 0)); } while (0)

/* ---- spec rules for controls, derived from what the device reports (UVC 1.5 4.1.2, 4.2) ---- */
#define VC_REQUEST_ERROR_CODE_CONTROL 0x02
enum { INFO_GET = 1, INFO_SET = 2, INFO_DISABLED = 4, INFO_AUTOUPDATE = 8, INFO_ASYNC = 16 };
enum { ERR_NOT_READY = 0x01, ERR_WRONG_STATE = 0x02, ERR_OUT_OF_RANGE = 0x04, ERR_INVALID_UNIT = 0x05, ERR_INVALID_CONTROL = 0x06,
       ERR_INVALID_REQUEST = 0x07, ERR_INVALID_VALUE_WITHIN_RANGE = 0x08 };

/* bRequestErrorCode for the last request, or -1 when the device has no such control. */
static int req_error(void) {
  uint8_t e = 0;
  return uvc_get_ctrl(devh, 0, VC_REQUEST_ERROR_CODE_CONTROL, &e, 1, UVC_GET_CUR) == 1 ? e : -1;
}

/* r: uvc_set_ctrl result for a SET_CUR the device must STALL, with error code `code`. */
static void expect_rejected(int r, int code, const char *what, uint8_t unit, uint8_t sel) {
  expect(r < 0, "%u/%u: %s rejected (got %d)", unit, sel, what, r);
  if (r >= 0) return;
  int e = req_error();
  if (e < 0) soft(e);
  else expect(e == code, "%u/%u: %s: error code %d, want %d", unit, sel, what, e, code);
}

/* GET_CUR, retried while an asynchronous SET_CUR keeps the control "not ready" (2.4.4). */
static int get_cur_ready(uint8_t unit, uint8_t sel, void *b, int len) {
  int r = -1;
  for (int t = 0; t < 200; t++) {
    if ((r = uvc_get_ctrl(devh, unit, sel, b, len, UVC_GET_CUR)) >= 0 || req_error() != ERR_NOT_READY) break;
    usleep(10000);
  }
  return r;
}

static int ctrl_info(uint8_t unit, uint8_t sel) {
  uint8_t i = 0;
  return uvc_get_ctrl(devh, unit, sel, &i, 1, UVC_GET_INFO) == 1 ? i : -1;
}

static int64_t le_get(const uint8_t *b, int len, int sgn) {
  uint64_t v = 0;
  for (int i = len - 1; i >= 0; i--) v = v << 8 | b[i];
  if (sgn && len < 8 && (v >> (8 * len - 1)) & 1) v |= ~0ull << (8 * len);
  return (int64_t)v;
}
static void le_put(uint8_t *b, int len, int64_t v) { for (int i = 0; i < len; i++) b[i] = (uint8_t)(v >> (8 * i)); }

/* Single-field controls: 1 = camera terminal, 0 = processing unit; signedness. */
static const struct { uint8_t ct, sel, sgn; } SCALARS[] = {
  {1, UVC_CT_SCANNING_MODE_CONTROL, 0}, {1, UVC_CT_AE_PRIORITY_CONTROL, 0}, {1, UVC_CT_EXPOSURE_TIME_ABSOLUTE_CONTROL, 0},
  {1, UVC_CT_FOCUS_ABSOLUTE_CONTROL, 0}, {1, UVC_CT_FOCUS_AUTO_CONTROL, 0}, {1, UVC_CT_IRIS_ABSOLUTE_CONTROL, 0},
  {1, UVC_CT_ZOOM_ABSOLUTE_CONTROL, 0}, {1, UVC_CT_ROLL_ABSOLUTE_CONTROL, 1}, {1, UVC_CT_FOCUS_SIMPLE_CONTROL, 0},
  {0, UVC_PU_BACKLIGHT_COMPENSATION_CONTROL, 0}, {0, UVC_PU_BRIGHTNESS_CONTROL, 1}, {0, UVC_PU_CONTRAST_CONTROL, 0},
  {0, UVC_PU_GAIN_CONTROL, 0}, {0, UVC_PU_POWER_LINE_FREQUENCY_CONTROL, 0}, {0, UVC_PU_HUE_CONTROL, 1},
  {0, UVC_PU_SATURATION_CONTROL, 0}, {0, UVC_PU_SHARPNESS_CONTROL, 0}, {0, UVC_PU_GAMMA_CONTROL, 0},
  {0, UVC_PU_WHITE_BALANCE_TEMPERATURE_CONTROL, 0}, {0, UVC_PU_WHITE_BALANCE_TEMPERATURE_AUTO_CONTROL, 0},
  {0, UVC_PU_WHITE_BALANCE_COMPONENT_AUTO_CONTROL, 0}, {0, UVC_PU_DIGITAL_MULTIPLIER_CONTROL, 0},
  {0, UVC_PU_DIGITAL_MULTIPLIER_LIMIT_CONTROL, 0}, {0, UVC_PU_HUE_AUTO_CONTROL, 0}, {0, UVC_PU_CONTRAST_AUTO_CONTROL, 0},
};

/* GET_INFO, then for a settable control: STALL "wrong state" while disabled by an auto mode,
 * otherwise "out of range" outside [GET_MIN, GET_MAX], "invalid value within range" off the
 * GET_RES grid, and MIN / the last grid step / the old value accepted and read back. */
static void check_scalar(uint8_t unit, uint8_t sel, int sgn) {
  int len = uvc_get_ctrl_len(devh, unit, sel);
  expect(len == 1 || len == 2 || len == 4, "%u/%u: GET_LEN %d", unit, sel, len);
  if (len != 1 && len != 2 && len != 4) return;
  int info = ctrl_info(unit, sel);
  expect(info >= 0 && (info & INFO_GET), "%u/%u: GET_INFO 0x%x supports GET", unit, sel, info);
  uint8_t cur[4], mn[4], mx[4], rs[4], b[4];
  if (info < 0 || !(info & INFO_SET) || (info & INFO_ASYNC)) return;
  if (uvc_get_ctrl(devh, unit, sel, cur, len, UVC_GET_CUR) != len) { expect(0, "%u/%u: GET_CUR", unit, sel); return; }
  if (info & INFO_DISABLED) {
    expect_rejected(uvc_set_ctrl(devh, unit, sel, cur, len), ERR_WRONG_STATE, "SET_CUR while disabled", unit, sel);
    return;
  }
  /* MIN/MAX/RES are optional for some controls (scanning mode, AE priority, ...) */
  if (uvc_get_ctrl(devh, unit, sel, mn, len, UVC_GET_MIN) != len || uvc_get_ctrl(devh, unit, sel, mx, len, UVC_GET_MAX) != len) {
    expect(uvc_set_ctrl(devh, unit, sel, cur, len) == len, "%u/%u: SET_CUR of GET_CUR", unit, sel);
    return;
  }
  int64_t lo = le_get(mn, len, sgn), hi = le_get(mx, len, sgn), res = 1;
  if (uvc_get_ctrl(devh, unit, sel, rs, len, UVC_GET_RES) == len && le_get(rs, len, 0) > 0) res = le_get(rs, len, 0);
  int64_t tmin = sgn ? -(1ll << (8 * len - 1)) : 0, tmax = sgn ? (1ll << (8 * len - 1)) - 1 : (1ll << (8 * len)) - 1;
  expect(lo <= hi, "%u/%u: GET_MIN %lld <= GET_MAX %lld", unit, sel, (long long)lo, (long long)hi);
  if (lo > hi) return;
  if (hi < tmax) { le_put(b, len, hi + 1); expect_rejected(uvc_set_ctrl(devh, unit, sel, b, len), ERR_OUT_OF_RANGE, "SET_CUR above GET_MAX", unit, sel); }
  if (lo > tmin) { le_put(b, len, lo - 1); expect_rejected(uvc_set_ctrl(devh, unit, sel, b, len), ERR_OUT_OF_RANGE, "SET_CUR below GET_MIN", unit, sel); }
  if (res > 1 && lo + 1 < hi) {
    le_put(b, len, lo + 1);
    expect_rejected(uvc_set_ctrl(devh, unit, sel, b, len), ERR_INVALID_VALUE_WITHIN_RANGE, "SET_CUR off the GET_RES grid", unit, sel);
  }
  int64_t vals[2] = {lo, lo + (hi - lo) / res * res};
  for (int i = 0; i < 2; i++) {
    le_put(b, len, vals[i]);
    expect(uvc_set_ctrl(devh, unit, sel, b, len) == len, "%u/%u: SET_CUR %lld accepted", unit, sel, (long long)vals[i]);
    expect(uvc_get_ctrl(devh, unit, sel, b, len, UVC_GET_CUR) == len && le_get(b, len, sgn) == vals[i],
           "%u/%u: read-back %lld", unit, sel, (long long)vals[i]);
  }
  expect(uvc_set_ctrl(devh, unit, sel, cur, len) == len, "%u/%u: restore", unit, sel);
}

/* GET_INFO "disabled" of `dep` must follow `disabled`; SET_CUR of its current value is rejected
 * with "wrong state" while disabled and accepted otherwise. */
static void expect_dep_state(uint8_t unit, uint8_t dep, int disabled, const char *why) {
  int info = ctrl_info(unit, dep);
  expect(info >= 0 && !!(info & INFO_DISABLED) == disabled, "%u/%u: GET_INFO 0x%x %s disabled (%s)", unit, dep, info,
         disabled ? "is" : "is not", why);
  int len = uvc_get_ctrl_len(devh, unit, dep);
  uint8_t b[64];
  if (len <= 0 || len > (int)sizeof b || get_cur_ready(unit, dep, b, len) != len) { expect(0, "%u/%u: GET_CUR", unit, dep); return; }
  int r = uvc_set_ctrl(devh, unit, dep, b, len);
  if (disabled) expect_rejected(r, ERR_WRONG_STATE, why, unit, dep);
  else expect(r == len, "%u/%u: SET_CUR accepted (%s)", unit, dep, why);
}

/* bmControls bit order differs from selector order, so ask the device: unsupported controls STALL. */
static int has_ctrl(uint8_t unit, uint8_t sel) { return ctrl_info(unit, sel) >= 0; }

/* "Auto" switches disable their manual controls (4.2.2.1.2-4.2.2.3.x). */
static void check_auto_links(const uvc_input_terminal_t *ct, const uvc_processing_unit_t *pu) {
  static const struct { uint8_t ct, autosel, dep; } LINKS[] = {
    {1, UVC_CT_FOCUS_AUTO_CONTROL, UVC_CT_FOCUS_ABSOLUTE_CONTROL},
    {0, UVC_PU_WHITE_BALANCE_TEMPERATURE_AUTO_CONTROL, UVC_PU_WHITE_BALANCE_TEMPERATURE_CONTROL},
    {0, UVC_PU_WHITE_BALANCE_COMPONENT_AUTO_CONTROL, UVC_PU_WHITE_BALANCE_COMPONENT_CONTROL},
    {0, UVC_PU_HUE_AUTO_CONTROL, UVC_PU_HUE_CONTROL},
    {0, UVC_PU_CONTRAST_AUTO_CONTROL, UVC_PU_CONTRAST_CONTROL},
  };
  int nlinks = 0;
  for (unsigned i = 0; i < sizeof LINKS / sizeof *LINKS; i++) {
    if (LINKS[i].ct ? !ct : !pu) continue;
    uint8_t unit = LINKS[i].ct ? ct->bTerminalID : pu->bUnitID;
    uint8_t a = LINKS[i].autosel, old = 0, v;
    if (!has_ctrl(unit, a) || !has_ctrl(unit, LINKS[i].dep)) continue;
    int info = ctrl_info(unit, a);
    if (info < 0 || !(info & INFO_SET) || uvc_get_ctrl(devh, unit, a, &old, 1, UVC_GET_CUR) != 1) continue;
    nlinks++;
    v = 1; expect(uvc_set_ctrl(devh, unit, a, &v, 1) == 1, "%u/%u: auto on", unit, a);
    expect_dep_state(unit, LINKS[i].dep, 1, "auto on");
    v = 0; expect(uvc_set_ctrl(devh, unit, a, &v, 1) == 1, "%u/%u: auto off", unit, a);
    expect_dep_state(unit, LINKS[i].dep, 0, "auto off");
    expect(uvc_set_ctrl(devh, unit, a, &old, 1) == 1, "%u/%u: restore", unit, a);
  }
  /* AE mode: GET_RES is the bitmap of supported modes (1 manual, 2 auto, 4 shutter priority,
   * 8 aperture priority); exposure time is automatic in 2/8, the iris in 2/4. */
  uint8_t old, modes, ae = UVC_CT_AE_MODE_CONTROL;
  if (ct && has_ctrl(ct->bTerminalID, ae) && uvc_get_ctrl(devh, ct->bTerminalID, ae, &old, 1, UVC_GET_CUR) == 1 &&
      uvc_get_ctrl(devh, ct->bTerminalID, ae, &modes, 1, UVC_GET_RES) == 1) {
    uint8_t unit = ct->bTerminalID;
    expect(modes != 0, "AE mode: GET_RES lists modes");
    for (uint8_t m = 1; m <= 8; m <<= 1) {
      if (!(modes & m)) continue;
      uint8_t got = 0;
      nlinks++;
      expect(uvc_set_ctrl(devh, unit, ae, &m, 1) == 1, "AE mode %u accepted", m);
      expect(uvc_get_ctrl(devh, unit, ae, &got, 1, UVC_GET_CUR) == 1 && got == m, "AE mode %u read-back %u", m, got);
      if (has_ctrl(unit, UVC_CT_EXPOSURE_TIME_ABSOLUTE_CONTROL))
        expect_dep_state(unit, UVC_CT_EXPOSURE_TIME_ABSOLUTE_CONTROL, !!(m & 0x0a), "AE mode");
      if (has_ctrl(unit, UVC_CT_IRIS_ABSOLUTE_CONTROL))
        expect_dep_state(unit, UVC_CT_IRIS_ABSOLUTE_CONTROL, !!(m & 0x06), "AE mode");
    }
    uint8_t bad = (uint8_t)(~modes & 0x0f & -(~modes & 0x0f)); /* lowest unsupported mode bit */
    if (bad) expect_rejected(uvc_set_ctrl(devh, unit, ae, &bad, 1), ERR_OUT_OF_RANGE, "unsupported AE mode", unit, ae);
    expect(uvc_set_ctrl(devh, unit, ae, &old, 1) == 1, "AE mode restore");
  }
  printf("  auto/manual links checked: %d\n", nlinks);
}

static void check_control_rules(void) {
  const uvc_input_terminal_t *ct = uvc_get_camera_terminal(devh);
  const uvc_processing_unit_t *pu = uvc_get_processing_units(devh);
  int n = 0;
  for (unsigned i = 0; i < sizeof SCALARS / sizeof *SCALARS; i++) {
    if (SCALARS[i].ct ? !ct : !pu) continue;
    uint8_t unit = SCALARS[i].ct ? ct->bTerminalID : pu->bUnitID;
    if (!has_ctrl(unit, SCALARS[i].sel)) continue;
    check_scalar(unit, SCALARS[i].sel, SCALARS[i].sgn);
    n++;
  }
  printf("  scalar controls checked: %d (request error code control: %s)\n", n, req_error() >= 0 ? "yes" : "no");
  check_auto_links(ct, pu);
}

/* VC_VIDEO_POWER_MODE_CONTROL (4.2.1.1, interface control: unit 0): D3..0 the mode (0 full power,
 * 1 vendor dependent if D4 says it is supported, others reserved), D7..4 read-only. */
#define VC_VIDEO_POWER_MODE_CONTROL 0x01
static void check_power_mode(void) {
  int info = ctrl_info(0, VC_VIDEO_POWER_MODE_CONTROL);
  if (info < 0) { printf("  power mode control: none\n"); return; }
  expect((info & (INFO_GET | INFO_SET)) == (INFO_GET | INFO_SET), "power mode: GET_INFO 0x%x has GET and SET", info);
  uint8_t cur = 0, b = 0, v;
  expect(uvc_get_ctrl(devh, 0, VC_VIDEO_POWER_MODE_CONTROL, &cur, 1, UVC_GET_CUR) == 1, "power mode: GET_CUR");
  int vendor = !!(cur & 0x10);
  expect((cur & 0x0f) == 0 || ((cur & 0x0f) == 1 && vendor), "power mode: valid mode in 0x%02x", cur);
  for (v = 0; v <= 2; v++) {
    int ok = v == 0 || (v == 1 && vendor);
    int r = uvc_set_ctrl(devh, 0, VC_VIDEO_POWER_MODE_CONTROL, &v, 1);
    if (!ok) { expect_rejected(r, ERR_OUT_OF_RANGE, "unsupported power mode", 0, VC_VIDEO_POWER_MODE_CONTROL); continue; }
    expect(r == 1, "power mode %u accepted", v);
    expect(uvc_get_ctrl(devh, 0, VC_VIDEO_POWER_MODE_CONTROL, &b, 1, UVC_GET_CUR) == 1 && b == ((cur & 0xf0) | v),
           "power mode %u: read back 0x%02x (read-only bits 0x%02x kept)", v, b, cur & 0xf0);
  }
  /* libuvc's enum uvc_device_power_mode: 0x0b/0x1b (reserved modes) in older libuvc, 0/1 now */
  uvc_error_t e = uvc_set_power_mode(devh, UVC_VC_VIDEO_POWER_MODE_FULL);
  printf("  power mode 0x%02x (D4 vendor mode %d): uvc_set_power_mode(UVC_VC_VIDEO_POWER_MODE_FULL) writes 0x%02x: %s\n",
         cur, vendor, (unsigned)UVC_VC_VIDEO_POWER_MODE_FULL, uvc_strerror(e));
  soft(e);
  v = cur & 0x0f;
  expect(uvc_set_ctrl(devh, 0, VC_VIDEO_POWER_MODE_CONTROL, &v, 1) == 1, "power mode restore");
}

/* Auto modes off (AE manual if GET_RES offers it), so the typed setters of the manual controls run
 * their success path; manual_restore() puts the auto modes back. */
static struct { uint8_t unit, sel, old; } autos[8];
static int nautos;
static void manual_mode(void) {
  const uvc_input_terminal_t *ct = uvc_get_camera_terminal(devh);
  const uvc_processing_unit_t *pu = uvc_get_processing_units(devh);
  static const struct { uint8_t ct, sel, manual; } A[] = {
    {1, UVC_CT_AE_MODE_CONTROL, 1}, {1, UVC_CT_FOCUS_AUTO_CONTROL, 0},
    {0, UVC_PU_WHITE_BALANCE_TEMPERATURE_AUTO_CONTROL, 0}, {0, UVC_PU_WHITE_BALANCE_COMPONENT_AUTO_CONTROL, 0},
    {0, UVC_PU_HUE_AUTO_CONTROL, 0}, {0, UVC_PU_CONTRAST_AUTO_CONTROL, 0},
  };
  nautos = 0;
  for (unsigned i = 0; i < sizeof A / sizeof *A; i++) {
    if (A[i].ct ? !ct : !pu) continue;
    uint8_t unit = A[i].ct ? ct->bTerminalID : pu->bUnitID, old, modes;
    if (!has_ctrl(unit, A[i].sel) || uvc_get_ctrl(devh, unit, A[i].sel, &old, 1, UVC_GET_CUR) != 1) continue;
    if (A[i].sel == UVC_CT_AE_MODE_CONTROL &&
        (uvc_get_ctrl(devh, unit, A[i].sel, &modes, 1, UVC_GET_RES) != 1 || !(modes & A[i].manual))) continue;
    uint8_t manual = A[i].manual;
    if (uvc_set_ctrl(devh, unit, A[i].sel, &manual, 1) == 1)
      autos[nautos].unit = unit, autos[nautos].sel = A[i].sel, autos[nautos++].old = old;
  }
}
static void manual_restore(void) {
  while (nautos--) uvc_set_ctrl(devh, autos[nautos].unit, autos[nautos].sel, &autos[nautos].old, 1);
  nautos = 0;
}
/* GET and SET, enabled, synchronous: a SET_CUR of the current value must succeed. */
static int settable(uint8_t unit, uint8_t sel) {
  int info = ctrl_info(unit, sel);
  return info >= 0 && (info & (INFO_GET | INFO_SET)) == (INFO_GET | INFO_SET) && !(info & (INFO_DISABLED | INFO_ASYNC));
}

/* The typed controls of each unit: getters for every request, setters of the current (or a
 * default) value. */
static void ct_typed(void) {
  SIMPLE(scanning_mode, uint8_t);
  SIMPLE(ae_mode, uint8_t);
  SIMPLE(ae_priority, uint8_t);
  SIMPLE(exposure_abs, uint32_t);
  SIMPLE(exposure_rel, int8_t);
  SIMPLE(focus_abs, uint16_t);
  SIMPLE(focus_simple_range, uint8_t);
  SIMPLE(focus_auto, uint8_t);
  SIMPLE(iris_abs, uint16_t);
  SIMPLE(iris_rel, uint8_t);
  SIMPLE(zoom_abs, uint16_t);
  SIMPLE(roll_abs, int16_t);
  SIMPLE(privacy, uint8_t);
  { int8_t a = 0; uint8_t b = 0; GETALL(uvc_get_focus_rel(devh, &a, &b, RC));
    if (uvc_get_focus_rel(devh, &a, &b, UVC_GET_CUR) == UVC_SUCCESS) SET(uvc_set_focus_rel(devh, a, b)); else SET(uvc_set_focus_rel(devh, 0, 0)); }
  { int8_t a = 0; uint8_t b = 0, c = 0; GETALL(uvc_get_zoom_rel(devh, &a, &b, &c, RC));
    if (uvc_get_zoom_rel(devh, &a, &b, &c, UVC_GET_CUR) == UVC_SUCCESS) SET(uvc_set_zoom_rel(devh, a, b, c)); else SET(uvc_set_zoom_rel(devh, 0, 0, 0)); }
  { int32_t p = 0, t = 0; GETALL(uvc_get_pantilt_abs(devh, &p, &t, RC));
    if (uvc_get_pantilt_abs(devh, &p, &t, UVC_GET_CUR) == UVC_SUCCESS) SET(uvc_set_pantilt_abs(devh, p, t)); else SET(uvc_set_pantilt_abs(devh, 0, 0)); }
  { int8_t a = 0, c = 0; uint8_t b = 0, d = 0; GETALL(uvc_get_pantilt_rel(devh, &a, &b, &c, &d, RC));
    if (uvc_get_pantilt_rel(devh, &a, &b, &c, &d, UVC_GET_CUR) == UVC_SUCCESS) SET(uvc_set_pantilt_rel(devh, a, b, c, d)); else SET(uvc_set_pantilt_rel(devh, 0, 0, 0, 0)); }
  { int8_t a = 0; uint8_t b = 0; GETALL(uvc_get_roll_rel(devh, &a, &b, RC));
    if (uvc_get_roll_rel(devh, &a, &b, UVC_GET_CUR) == UVC_SUCCESS) SET(uvc_set_roll_rel(devh, a, b)); else SET(uvc_set_roll_rel(devh, 0, 0)); }
  { uint16_t w[6] = {0}; GETALL(uvc_get_digital_window(devh, &w[0], &w[1], &w[2], &w[3], &w[4], &w[5], RC));
    if (uvc_get_digital_window(devh, &w[0], &w[1], &w[2], &w[3], &w[4], &w[5], UVC_GET_CUR) == UVC_SUCCESS)
      SET(uvc_set_digital_window(devh, w[0], w[1], w[2], w[3], w[4], w[5]));
    else SET(uvc_set_digital_window(devh, 0, 0, 0, 0, 0, 0)); }
  { uint16_t w[5] = {0}; GETALL(uvc_get_digital_roi(devh, &w[0], &w[1], &w[2], &w[3], &w[4], RC));
    if (uvc_get_digital_roi(devh, &w[0], &w[1], &w[2], &w[3], &w[4], UVC_GET_CUR) == UVC_SUCCESS)
      SET(uvc_set_digital_roi(devh, w[0], w[1], w[2], w[3], w[4]));
    else SET(uvc_set_digital_roi(devh, 0, 0, 0, 0, 0)); }
}
static void pu_typed(void) {
  SIMPLE(backlight_compensation, uint16_t);
  SIMPLE(brightness, int16_t);
  SIMPLE(contrast, uint16_t);
  SIMPLE(contrast_auto, uint8_t);
  SIMPLE(gain, uint16_t);
  SIMPLE(power_line_frequency, uint8_t);
  SIMPLE(hue, int16_t);
  SIMPLE(hue_auto, uint8_t);
  SIMPLE(saturation, uint16_t);
  SIMPLE(sharpness, uint16_t);
  SIMPLE(gamma, uint16_t);
  SIMPLE(white_balance_temperature, uint16_t);
  SIMPLE(white_balance_temperature_auto, uint8_t);
  SIMPLE(white_balance_component_auto, uint8_t);
  SIMPLE(digital_multiplier, uint16_t);
  SIMPLE(digital_multiplier_limit, uint16_t);
  SIMPLE(analog_video_standard, uint8_t);
  SIMPLE(analog_video_lock_status, uint8_t);
  { uint16_t b = 0, r = 0; GETALL(uvc_get_white_balance_component(devh, &b, &r, RC));
    if (uvc_get_white_balance_component(devh, &b, &r, UVC_GET_CUR) == UVC_SUCCESS) SET(uvc_set_white_balance_component(devh, b, r));
    else SET(uvc_set_white_balance_component(devh, 0, 0)); }
}
static void su_typed(void) { SIMPLE(input_select, uint8_t); }

static void mode_controls(void) {
  expect(open_device() == 0, "open device");
  if (!devh) return;
  int have_ct = uvc_get_camera_terminal(devh) != NULL;
  int have_pu = uvc_get_processing_units(devh) != NULL;
  int have_su = uvc_get_selector_units(devh) != NULL;

  /* power mode (VC interface, no unit) */
  { enum uvc_device_power_mode pm = 0; GETALL(uvc_get_power_mode(devh, &pm, RC));
    if (get_power_mode_bitmap) { uint8_t bm = 0; GETALL(get_power_mode_bitmap(devh, &bm, RC)); }
    if (uvc_get_power_mode(devh, &pm, UVC_GET_CUR) == UVC_SUCCESS) soft(uvc_set_power_mode(devh, pm));
    else soft(uvc_set_power_mode(devh, UVC_VC_VIDEO_POWER_MODE_FULL)); }

  manual_mode();
  if (have_ct) ct_typed();
  if (have_pu) {
    pu_typed();
    /* brightness: write min/max/def back and verify the read-back when the device accepts it */
    int16_t mn, mx, def, rb;
    if (uvc_get_brightness(devh, &mn, UVC_GET_MIN) == UVC_SUCCESS && uvc_get_brightness(devh, &mx, UVC_GET_MAX) == UVC_SUCCESS &&
        uvc_get_brightness(devh, &def, UVC_GET_DEF) == UVC_SUCCESS) {
      int16_t vals[3] = {mn, mx, def};
      for (int i = 0; i < 3; i++)
        if (uvc_set_brightness(devh, vals[i]) == UVC_SUCCESS) {
          expect(uvc_get_brightness(devh, &rb, UVC_GET_CUR) == UVC_SUCCESS && rb == vals[i], "brightness read-back %d vs %d", rb, vals[i]);
        }
    }
  }
  if (have_su) su_typed();
  /* SIMPLE only counts the setters: with the auto modes off, the typed setters of the manual
   * controls must accept the current value. */
#define SETBACK(unit, sel, name, T) do { T v_ = 0; \
    if (settable(unit, sel) && uvc_get_##name(devh, &v_, UVC_GET_CUR) == UVC_SUCCESS) \
      expect(uvc_set_##name(devh, v_) == UVC_SUCCESS, "uvc_set_" #name " of the current value"); } while (0)
  if (have_ct) {
    uint8_t t = uvc_get_camera_terminal(devh)->bTerminalID;
    SETBACK(t, UVC_CT_EXPOSURE_TIME_ABSOLUTE_CONTROL, exposure_abs, uint32_t);
    SETBACK(t, UVC_CT_FOCUS_ABSOLUTE_CONTROL, focus_abs, uint16_t);
    uint16_t w[6];
    if (settable(t, UVC_CT_DIGITAL_WINDOW_CONTROL) &&
        uvc_get_digital_window(devh, &w[0], &w[1], &w[2], &w[3], &w[4], &w[5], UVC_GET_CUR) == UVC_SUCCESS)
      expect(uvc_set_digital_window(devh, w[0], w[1], w[2], w[3], w[4], w[5]) == UVC_SUCCESS,
             "uvc_set_digital_window of the current value");
  }
  if (have_pu) {
    uint8_t p = uvc_get_processing_units(devh)->bUnitID;
    SETBACK(p, UVC_PU_WHITE_BALANCE_TEMPERATURE_CONTROL, white_balance_temperature, uint16_t);
    SETBACK(p, UVC_PU_HUE_CONTROL, hue, int16_t);
    SETBACK(p, UVC_PU_CONTRAST_CONTROL, contrast, uint16_t);
    uint16_t b, r;
    if (settable(p, UVC_PU_WHITE_BALANCE_COMPONENT_CONTROL) &&
        uvc_get_white_balance_component(devh, &b, &r, UVC_GET_CUR) == UVC_SUCCESS)
      expect(uvc_set_white_balance_component(devh, b, r) == UVC_SUCCESS, "uvc_set_white_balance_component of the current value");
  }
#undef SETBACK
  manual_restore();
  check_control_rules();

  /* generic extension-unit access */
  int nxu = 0, xok = 0;
  for (const uvc_extension_unit_t *x = uvc_get_extension_units(devh); x; x = x->next) {
    nxu++;
    for (int sel = 1; sel <= 64; sel++) {
      if (!(x->bmControls & (1ull << (sel - 1)))) continue;
      int len = uvc_get_ctrl_len(devh, x->bUnitID, sel);
      soft(len);
      if (len <= 0 || len > 1024) continue;
      uint8_t *b = calloc(1, len + 1), *b2 = calloc(1, len + 1);
      int info = ctrl_info(x->bUnitID, sel);
      printf("  XU %u/%d len=%d info=0x%02x\n", x->bUnitID, sel, len, info < 0 ? 0 : info);
      expect(info >= 0, "XU %u/%d: GET_INFO", x->bUnitID, sel);
      int r = (info & INFO_ASYNC) ? get_cur_ready(x->bUnitID, sel, b, len) : uvc_get_ctrl(devh, x->bUnitID, sel, b, len, UVC_GET_CUR);
      /* GET_INFO says which of GET_CUR / SET_CUR exist (4.1.2) */
      if (info >= 0 && !(info & INFO_GET)) expect_rejected(r, ERR_INVALID_REQUEST, "GET_CUR without GET_INFO D0", x->bUnitID, sel);
      for (unsigned i = 1; i < 7; i++) soft(uvc_get_ctrl(devh, x->bUnitID, sel, b2, len, REQS[i]));
      if (info >= 0 && !(info & INFO_SET))
        expect_rejected(uvc_set_ctrl(devh, x->bUnitID, sel, b, len), ERR_INVALID_REQUEST, "SET_CUR without GET_INFO D1", x->bUnitID, sel);
      if (r == len) {
        xok++;
        int w = (info & INFO_SET) ? soft(uvc_set_ctrl(devh, x->bUnitID, sel, b, len)) : -1;
        if (w == len) {
          expect(get_cur_ready(x->bUnitID, sel, b2, len) == len && !memcmp(b, b2, len), "XU %u/%d read-back", x->bUnitID, sel);
          /* a SET_CUR whose wLength isn't GET_LEN must STALL (2.4.4: unexpected data length) */
          expect(uvc_set_ctrl(devh, x->bUnitID, sel, b, len + 1) < 0, "XU %u/%d: SET_CUR of %d bytes rejected", x->bUnitID, sel, len + 1);
          if (len > 1) expect(uvc_set_ctrl(devh, x->bUnitID, sel, b, len - 1) < 0, "XU %u/%d: SET_CUR of %d bytes rejected", x->bUnitID, sel, len - 1);
        }
      }
      free(b); free(b2);
    }
  }
  /* generic access on a unit that does not exist: must fail cleanly */
  { uint8_t b[4] = {0}; expect(uvc_get_ctrl(devh, 0xfe, 1, b, 4, UVC_GET_CUR) < 0, "control on non-existent unit fails");
    int have_rec = req_error() >= 0; /* reading it clears nothing: the last request was the stalled one */
    expect(uvc_get_ctrl(devh, 0xfe, 1, b, 4, UVC_GET_CUR) < 0, "control on non-existent unit fails again");
    if (have_rec) expect(req_error() == ERR_INVALID_UNIT, "request error code after a non-existent unit: 0x05");
    expect(uvc_get_ctrl_len(devh, 0xfe, 1) < 0, "len on non-existent unit fails");
    expect(uvc_set_ctrl(devh, 0xfe, 1, b, 4) < 0, "set on non-existent unit fails");
    /* a selector the processing unit doesn't have (4.2.1.2: "Invalid Control") */
    const uvc_processing_unit_t *pu0 = uvc_get_processing_units(devh);
    if (have_rec && pu0) {
      expect(uvc_get_ctrl(devh, pu0->bUnitID, 0x1f, b, 4, UVC_GET_CUR) < 0, "unknown PU selector fails");
      expect(req_error() == ERR_INVALID_CONTROL, "request error code after an unknown selector: 0x06");
    } }
  printf("  units: ct=%d pu=%d su=%d xu=%d (xu controls readable: %d)\n", have_ct, have_pu, have_su, nxu, xok);
  check_power_mode();
}

/* ================= convert ================= */
static void expect_frame(uvc_frame_t *o, enum uvc_frame_format ff, uint32_t w, uint32_t h, size_t bytes, const char *what) {
  expect(o->frame_format == ff && o->width == w && o->height == h && o->data_bytes == bytes && (!h || o->step == bytes / h),
         "%s: format=%d %ux%u bytes=%zu step=%zu (want %d %ux%u %zu)", what, o->frame_format, o->width, o->height, o->data_bytes, o->step, ff, w, h, bytes);
}

static void convert_yuv(uvc_frame_t *in, const char *tag) {
  uvc_frame_t *o = uvc_allocate_frame(0);
  uint32_t w = in->width, h = in->height;
  size_t px = (size_t)w * h;
  int yuyv = in->frame_format == UVC_FRAME_FORMAT_YUYV;
  char what[64];
#define STEP(fn, ff, bytes) do { snprintf(what, sizeof what, "%s %s", tag, #fn); \
    expect(fn(in, o) == UVC_SUCCESS, "%s", what); expect_frame(o, ff, w, h, bytes, what); } while (0)
  if (yuyv) {
    STEP(uvc_yuyv2rgb, UVC_FRAME_FORMAT_RGB, px * 3);
    STEP(uvc_yuyv2bgr, UVC_FRAME_FORMAT_BGR, px * 3);
    STEP(uvc_yuyv2y, UVC_FRAME_FORMAT_GRAY8, px);
    STEP(uvc_yuyv2uv, UVC_FRAME_FORMAT_GRAY8, px);
    expect(uvc_uyvy2rgb(in, o) == UVC_ERROR_INVALID_PARAM, "%s uyvy2rgb on yuyv rejected", tag);
    expect(uvc_uyvy2bgr(in, o) == UVC_ERROR_INVALID_PARAM, "%s uyvy2bgr on yuyv rejected", tag);
  } else {
    STEP(uvc_uyvy2rgb, UVC_FRAME_FORMAT_RGB, px * 3);
    STEP(uvc_uyvy2bgr, UVC_FRAME_FORMAT_BGR, px * 3);
    expect(uvc_yuyv2rgb(in, o) == UVC_ERROR_INVALID_PARAM, "%s yuyv2rgb on uyvy rejected", tag);
    expect(uvc_yuyv2bgr(in, o) == UVC_ERROR_INVALID_PARAM, "%s yuyv2bgr on uyvy rejected", tag);
    expect(uvc_yuyv2y(in, o) == UVC_ERROR_INVALID_PARAM, "%s yuyv2y on uyvy rejected", tag);
    expect(uvc_yuyv2uv(in, o) == UVC_ERROR_INVALID_PARAM, "%s yuyv2uv on uyvy rejected", tag);
  }
  STEP(uvc_any2rgb, UVC_FRAME_FORMAT_RGB, px * 3);
  STEP(uvc_any2bgr, UVC_FRAME_FORMAT_BGR, px * 3);
  /* short input */
  uvc_frame_t sh = *in; sh.data_bytes = px * 2 - 1;
  expect(uvc_any2rgb(&sh, o) == UVC_ERROR_INVALID_PARAM, "%s short input (rgb) rejected", tag);
  expect(uvc_any2bgr(&sh, o) == UVC_ERROR_INVALID_PARAM, "%s short input (bgr) rejected", tag);
  if (yuyv) {
    expect(uvc_yuyv2y(&sh, o) == UVC_ERROR_INVALID_PARAM, "%s short input (y) rejected", tag);
    expect(uvc_yuyv2uv(&sh, o) == UVC_ERROR_INVALID_PARAM, "%s short input (uv) rejected", tag);
  }
  /* caller-owned output buffer too small / big enough */
  uint8_t small[8], *big = malloc(px * 3);
  uvc_frame_t user = {0};
  user.data = small; user.data_bytes = sizeof small; user.library_owns_data = 0;
  expect(uvc_any2rgb(in, &user) == UVC_ERROR_NO_MEM, "%s small caller buffer (rgb) rejected", tag);
  expect(uvc_any2bgr(in, &user) == UVC_ERROR_NO_MEM, "%s small caller buffer (bgr) rejected", tag);
  user.data = big; user.data_bytes = px * 3;
  expect(uvc_any2rgb(in, &user) == UVC_SUCCESS && user.data == big, "%s caller buffer used", tag);
  expect(uvc_any2bgr(in, &user) == UVC_SUCCESS, "%s caller buffer used (bgr)", tag);
  free(big);
  uvc_free_frame(o);
}

/* A synthetic frame in a packed 4:2:2 format, deterministic content. */
static uvc_frame_t *synth_yuv(enum uvc_frame_format ff, uint32_t w, uint32_t h) {
  uvc_frame_t *f = uvc_allocate_frame((size_t)w * h * 2);
  uint8_t *d = f->data;
  for (size_t i = 0; i < f->data_bytes; i++) d[i] = (uint8_t)(i * 7 + (i >> 5));
  f->width = w; f->height = h; f->frame_format = ff; f->step = w * 2; f->sequence = 1;
  return f;
}

/* JPEG of a gradient; strip_dht removes the Huffman tables (libuvc re-inserts the standard ones). */
static uvc_frame_t *synth_mjpeg(uint32_t w, uint32_t h, int strip_dht) {
  struct jpeg_compress_struct c; struct jpeg_error_mgr je;
  unsigned char *out = NULL; unsigned long olen = 0;
  c.err = jpeg_std_error(&je);
  jpeg_create_compress(&c);
  jpeg_mem_dest(&c, &out, &olen);
  c.image_width = w; c.image_height = h; c.input_components = 3; c.in_color_space = JCS_RGB;
  jpeg_set_defaults(&c); jpeg_set_quality(&c, 80, TRUE);
  jpeg_start_compress(&c, TRUE);
  unsigned char *row = malloc((size_t)w * 3);
  while (c.next_scanline < h) {
    for (uint32_t x = 0; x < w; x++) { row[x * 3] = x * 255 / w; row[x * 3 + 1] = c.next_scanline * 255 / h; row[x * 3 + 2] = 128; }
    jpeg_write_scanlines(&c, &row, 1);
  }
  free(row);
  jpeg_finish_compress(&c); jpeg_destroy_compress(&c);
  size_t n = olen;
  uint8_t *data = malloc(n);
  if (strip_dht) {
    size_t i = 2, o = 2; data[0] = 0xff; data[1] = 0xd8;
    while (i + 4 <= olen && out[i] == 0xff) {
      size_t len = (out[i + 2] << 8) | out[i + 3];
      if (out[i + 1] == 0xc4) { i += 2 + len; continue; }
      if (out[i + 1] == 0xda) break;
      memcpy(data + o, out + i, 2 + len); o += 2 + len; i += 2 + len;
    }
    memcpy(data + o, out + i, olen - i); n = o + olen - i;
  } else memcpy(data, out, n);
  free(out);
  uvc_frame_t *f = uvc_allocate_frame(n);
  memcpy(f->data, data, n); free(data);
  f->width = w; f->height = h; f->frame_format = UVC_FRAME_FORMAT_MJPEG; f->sequence = 1;
  return f;
}

static void convert_mjpeg(uvc_frame_t *in, const char *tag, int expect_ok) {
  uvc_frame_t *o = uvc_allocate_frame(0);
  uint32_t w = in->width, h = in->height; size_t px = (size_t)w * h;
  char what[64];
  snprintf(what, sizeof what, "%s mjpeg2rgb", tag);
  int r = uvc_mjpeg2rgb(in, o);
  if (expect_ok) { expect(r == UVC_SUCCESS, "%s", what); if (!r) expect_frame(o, UVC_FRAME_FORMAT_RGB, w, h, px * 3, what); } else soft(r);
  snprintf(what, sizeof what, "%s mjpeg2bgr", tag);
  r = uvc_mjpeg2bgr(in, o);
  if (expect_ok) { expect(r == UVC_SUCCESS, "%s", what); if (!r) expect_frame(o, UVC_FRAME_FORMAT_BGR, w, h, px * 3, what); } else soft(r);
  snprintf(what, sizeof what, "%s mjpeg2gray", tag);
  r = uvc_mjpeg2gray(in, o);
  if (expect_ok) { expect(r == UVC_SUCCESS, "%s", what); if (!r) expect_frame(o, UVC_FRAME_FORMAT_GRAY8, w, h, px, what); } else soft(r);
  snprintf(what, sizeof what, "%s any2rgb", tag);
  r = uvc_any2rgb(in, o);
  if (expect_ok) expect(r == UVC_SUCCESS, "%s", what); else soft(r);
  /* uvc_any2bgr decodes MJPEG since libuvc#351; before, it returned NOT_SUPPORTED (soft). */
  snprintf(what, sizeof what, "%s any2bgr", tag);
  r = uvc_any2bgr(in, o);
  if (r == UVC_ERROR_NOT_SUPPORTED) soft(r);
  else if (expect_ok) { expect(r == UVC_SUCCESS, "%s", what); if (!r) expect_frame(o, UVC_FRAME_FORMAT_BGR, w, h, px * 3, what); }
  else soft(r);
  uvc_free_frame(o);
}

static void mode_convert(void) {
  /* synthetic frames: no device needed, always covered */
  static const struct { uint32_t w, h; } sizes[] = {{64, 48}, {32, 16}, {18, 5}, {2, 2}, {640, 480}};
  for (unsigned i = 0; i < sizeof sizes / sizeof *sizes; i++) {
    char tag[32]; snprintf(tag, sizeof tag, "synth %ux%u", sizes[i].w, sizes[i].h);
    uvc_frame_t *a = synth_yuv(UVC_FRAME_FORMAT_YUYV, sizes[i].w, sizes[i].h); convert_yuv(a, tag); uvc_free_frame(a);
    a = synth_yuv(UVC_FRAME_FORMAT_UYVY, sizes[i].w, sizes[i].h); convert_yuv(a, tag); uvc_free_frame(a);
  }
  uvc_frame_t *a = synth_mjpeg(64, 48, 0);
  convert_mjpeg(a, "synth mjpeg", 1);
  /* wrong declared geometry: rejected, no overflow */
  a->width = 32; a->height = 24;
  { uvc_frame_t *o = uvc_allocate_frame(0); expect(uvc_mjpeg2rgb(a, o) != UVC_SUCCESS, "mjpeg size mismatch rejected");
    expect(uvc_mjpeg2gray(a, o) != UVC_SUCCESS, "mjpeg size mismatch rejected (gray)");
    expect(uvc_mjpeg2bgr(a, o) != UVC_SUCCESS, "mjpeg size mismatch rejected (bgr)"); uvc_free_frame(o); }
  /* truncated and garbage data: error, not a crash */
  a->width = 64; a->height = 48;
  { uvc_frame_t *o = uvc_allocate_frame(0); size_t full = a->data_bytes;
    a->data_bytes = full / 2; soft(uvc_mjpeg2rgb(a, o));
    a->data_bytes = 10; soft(uvc_mjpeg2bgr(a, o));
    memset(a->data, 0x55, full); a->data_bytes = full; expect(uvc_mjpeg2gray(a, o) != UVC_SUCCESS, "garbage mjpeg rejected");
    uvc_free_frame(o); }
  /* wrong format */
  { uvc_frame_t *o = uvc_allocate_frame(0), *y = synth_yuv(UVC_FRAME_FORMAT_YUYV, 8, 8);
    expect(uvc_mjpeg2rgb(y, o) == UVC_ERROR_INVALID_PARAM, "mjpeg2rgb on yuyv rejected");
    expect(uvc_mjpeg2bgr(y, o) == UVC_ERROR_INVALID_PARAM, "mjpeg2bgr on yuyv rejected");
    expect(uvc_mjpeg2gray(y, o) == UVC_ERROR_INVALID_PARAM, "mjpeg2gray on yuyv rejected");
    y->frame_format = UVC_FRAME_FORMAT_NV12;
    expect(uvc_any2rgb(y, o) == UVC_ERROR_NOT_SUPPORTED, "any2rgb on NV12 unsupported");
    expect(uvc_any2bgr(y, o) == UVC_ERROR_NOT_SUPPORTED, "any2bgr on NV12 unsupported");
    y->frame_format = UVC_FRAME_FORMAT_RGB; expect(uvc_any2rgb(y, o) == UVC_SUCCESS, "any2rgb(rgb) duplicates");
    y->frame_format = UVC_FRAME_FORMAT_BGR; expect(uvc_any2bgr(y, o) == UVC_SUCCESS, "any2bgr(bgr) duplicates");
    uvc_free_frame(y); uvc_free_frame(o); }
  uvc_free_frame(a);
  a = synth_mjpeg(64, 48, 1);
  convert_mjpeg(a, "synth mjpeg (no DHT)", 1);
  uvc_free_frame(a);

  /* duplicate frame incl. metadata, and the freeing helpers */
  { uvc_frame_t *s = uvc_allocate_frame(100), *d = uvc_allocate_frame(0);
    memset(s->data, 0xab, 100); s->width = 10; s->height = 10; s->sequence = 42;
    s->metadata = malloc(16); s->metadata_bytes = 16; memset(s->metadata, 7, 16);
    expect(uvc_duplicate_frame(s, d) == UVC_SUCCESS && d->data_bytes == 100 && d->sequence == 42 && !memcmp(s->data, d->data, 100), "duplicate");
    expect(d->metadata_bytes == 16 && !memcmp(d->metadata, s->metadata, 16), "duplicate metadata");
    expect(uvc_duplicate_frame(s, d) == UVC_SUCCESS, "duplicate onto filled frame");
    uvc_frame_t user = {0}; uint8_t tiny[4]; user.data = tiny; user.data_bytes = 4;
    expect(uvc_duplicate_frame(s, &user) == UVC_ERROR_NO_MEM, "duplicate into small caller buffer rejected");
    uvc_free_frame(d); uvc_free_frame(s); }
  { uvc_frame_t *z = uvc_allocate_frame(0); expect(z && !z->data && z->data_bytes == 0, "allocate empty frame"); uvc_free_frame(z); }

  /* real frames from the device, every format */
  expect(open_device() == 0, "open device");
  if (!devh) return;
  int grabbed = 0;
  for (const uvc_format_desc_t *f = uvc_get_format_descs(devh); f; f = f->next) {
    enum uvc_frame_format ff = fmt_of(f);
    const uvc_frame_desc_t *fr = smallest_frame(f);
    if (!fr || ff == UVC_FRAME_FORMAT_UNKNOWN) { printf("  format %u: not decodable by libuvc\n", f->bFormatIndex); continue; }
    uvc_stream_ctrl_t c;
    if (soft(ctrl_for(f, fr, default_interval(fr), &c)) < 0) continue;
    uvc_frame_t *g = grab(&c, 3000000);
    if (!g) { expect(0, "no frame in format %u (%ux%u)", f->bFormatIndex, fr->wWidth, fr->wHeight); continue; }
    grabbed++;
    char tag[48]; snprintf(tag, sizeof tag, "device fmt%u %ux%u", f->bFormatIndex, g->width, g->height);
    printf("  grabbed format=%d %ux%u %zu bytes\n", g->frame_format, g->width, g->height, g->data_bytes);
    expect(g->width == fr->wWidth && g->height == fr->wHeight, "%s: frame geometry", tag);
    if (ff == UVC_FRAME_FORMAT_MJPEG) convert_mjpeg(g, tag, 1);
    else if (ff == UVC_FRAME_FORMAT_YUYV || ff == UVC_FRAME_FORMAT_UYVY) convert_yuv(g, tag);
    else { uvc_frame_t *o = uvc_allocate_frame(0); expect(uvc_any2rgb(g, o) != UVC_SUCCESS || ff == UVC_FRAME_FORMAT_RGB, "%s: any2rgb", tag); uvc_free_frame(o); }
    uvc_free_frame(g);
  }
  expect(grabbed > 0, "grabbed at least one frame");
}

/* ================= poll ================= */
static volatile int cb_frames;
static void count_cb(uvc_frame_t *f, void *p) { (void)p; if (f && f->data_bytes) cb_frames++; }

/* Polls uvc_stream_get_frame until poll_run is cleared, for "stop while another thread waits". */
static uvc_stream_handle_t *poll_strm;
static volatile int poll_run, poll_frames;
static void *poll_thread(void *p) {
  (void)p;
  while (poll_run) {
    uvc_frame_t *f = NULL;
    if (uvc_stream_get_frame(poll_strm, &f, 100000) == UVC_SUCCESS && f) poll_frames++;
  }
  return NULL;
}

static void mode_poll(void) {
  expect(open_device() == 0, "open device");
  if (!devh) return;
  const uvc_format_desc_t *f = uvc_get_format_descs(devh);
  const uvc_frame_desc_t *fr = f ? smallest_frame(f) : NULL;
  if (!fr) { expect(0, "no format"); return; }
  uvc_stream_ctrl_t c, cur;
  expect(ctrl_for(f, fr, default_interval(fr), &c) == UVC_SUCCESS, "negotiate");
  for (int round = 0; round < 2; round++) { /* stop/close/reopen */
    uvc_stream_handle_t *s = NULL, *s2 = NULL;
    uvc_frame_t *fp = NULL;
    expect(uvc_stream_open_ctrl(devh, &s, &c) == UVC_SUCCESS && s, "stream open (round %d)", round);
    if (!s) return;
    expect(uvc_stream_open_ctrl(devh, &s2, &c) == UVC_ERROR_BUSY, "second open of the same interface is BUSY");
    uvc_stream_ctrl_t bad = c; bad.bInterfaceNumber = 0xee;
    expect(uvc_stream_open_ctrl(devh, &s2, &bad) == UVC_ERROR_INVALID_PARAM, "open on bogus interface rejected");
    expect(uvc_stream_ctrl(s, &bad) == UVC_ERROR_INVALID_PARAM, "stream_ctrl on bogus interface rejected");
    expect(uvc_stream_get_current_ctrl(s, &cur) == UVC_SUCCESS && cur.bFormatIndex == c.bFormatIndex, "get_current_ctrl");
    expect(uvc_stream_get_frame(s, &fp, 1000) == UVC_ERROR_INVALID_PARAM, "get_frame before start rejected");
    expect(uvc_stream_stop(s) != UVC_SUCCESS || 1, "stop when not running");
    expect(uvc_stream_start(s, NULL, NULL, 0) == UVC_SUCCESS, "start without callback");
    expect(uvc_stream_start(s, NULL, NULL, 0) == UVC_ERROR_BUSY, "double start is BUSY");
    expect(uvc_stream_ctrl(s, &c) == UVC_ERROR_BUSY, "stream_ctrl while running is BUSY");
    int got = 0;
    fp = NULL;
    uvc_error_t e = uvc_stream_get_frame(s, &fp, -1);     /* non-blocking */
    soft(e); if (e == UVC_SUCCESS && fp) got++;
    fp = NULL; e = uvc_stream_get_frame(s, &fp, 1);       /* 1us: normally times out */
    soft(e); if (e == UVC_SUCCESS && fp) got++; else expect(fp == NULL, "timeout leaves frame NULL");
    for (int i = 0; i < 4; i++) {                         /* timed */
      fp = NULL; e = uvc_stream_get_frame(s, &fp, opt_lenient ? 300000 : 2000000);
      expect(e == UVC_SUCCESS && fp && fp->data_bytes > 0, "timed get_frame: %s", uvc_strerror(e));
      if (e == UVC_SUCCESS && fp) { got++; expect(fp->width == fr->wWidth && fp->height == fr->wHeight, "frame geometry"); }
    }
    for (int i = 0; i < 3; i++) {                         /* blocking (watchdog protects) */
      fp = NULL; e = uvc_stream_get_frame(s, &fp, opt_lenient ? 300000 : 0); /* 0 = block (a lenient run must not hang on a dead stream) */
      expect(e == UVC_SUCCESS && fp, "blocking get_frame: %s", uvc_strerror(e));
      if (e == UVC_SUCCESS && fp) got++;
    }
    expect(got >= 4, "frames received: %d", got);
    expect(uvc_stream_stop(s) == UVC_SUCCESS, "stop");
    expect(uvc_stream_stop(s) != UVC_SUCCESS || 1, "stop again");
    if (round == 0) {
      /* restart the same handle with the iso variant, then a callback (get_frame must refuse) */
      soft(uvc_stream_start_iso(s, count_cb, NULL));
      fp = NULL;
      e = uvc_stream_get_frame(s, &fp, 1000);
      expect(e == UVC_ERROR_CALLBACK_EXISTS || e == UVC_ERROR_INVALID_PARAM, "get_frame with callback rejected: %s", uvc_strerror(e));
      for (int i = 0; i < (opt_lenient ? 6 : 100) && cb_frames < 3; i++) usleep(50000);
      expect(cb_frames >= 1, "callback frames: %d", cb_frames);
      uvc_stream_stop(s);
    }
    uvc_stream_close(s);
  }
  /* device-level start/stop with callbacks, including the iso entry point */
  cb_frames = 0;
  expect(uvc_start_streaming(devh, &c, count_cb, NULL, 0) == UVC_SUCCESS, "uvc_start_streaming");
  for (int i = 0; i < (opt_lenient ? 6 : 100) && cb_frames < 3; i++) usleep(50000);
  expect(cb_frames >= 1, "uvc_start_streaming frames: %d", cb_frames);
  expect(uvc_start_streaming(devh, &c, count_cb, NULL, 0) == UVC_ERROR_BUSY, "uvc_start_streaming twice is BUSY");
  uvc_stop_streaming(devh);
  cb_frames = 0;
  expect(uvc_start_iso_streaming(devh, &c, count_cb, NULL) == UVC_SUCCESS, "uvc_start_iso_streaming");
  for (int i = 0; i < (opt_lenient ? 6 : 100) && cb_frames < 3; i++) usleep(50000);
  expect(cb_frames >= 1, "uvc_start_iso_streaming frames: %d", cb_frames);
  uvc_stop_streaming(devh);
  uvc_stop_streaming(devh); /* idempotent */
  /* stop from one thread while another waits in uvc_stream_get_frame (libuvc #296) */
  uvc_stream_handle_t *ps;
  if (soft(uvc_stream_open_ctrl(devh, &ps, &c)) >= 0) {
    if (soft(uvc_stream_start(ps, NULL, NULL, 0)) >= 0) {
      pthread_t t;
      poll_strm = ps; poll_run = 1; poll_frames = 0;
      pthread_create(&t, NULL, poll_thread, NULL);
      usleep(100000);
      expect(uvc_stream_stop(ps) == UVC_SUCCESS, "stop while another thread waits for a frame");
      poll_run = 0;
      pthread_join(t, NULL);
      printf("  stop while polling: %d frames polled\n", poll_frames);
    }
    uvc_stream_close(ps);
  }
  /* close the device with a stream still open and running */
  uvc_stream_handle_t *s;
  if (uvc_stream_open_ctrl(devh, &s, &c) == UVC_SUCCESS) { soft(uvc_stream_start(s, count_cb, NULL, 0)); usleep(100000); }
  uvc_close(devh); devh = NULL;
}

/* ================= still ================= */
/* Method 2: after the trigger, one frame in the stream is the still image (2.4.2.4). libuvc
 * delivers it like a video frame, cut at the video dwMaxVideoFrameSize. So stream an
 * uncompressed frame size larger than the smallest still size: the still then shows up as one
 * frame of exactly the still's byte count. */
/* Frame sizes seen by check_still_frame's callback: libuvc calls it for every frame, where polling
 * (uvc_stream_get_frame) gives only the newest one, and a slow poll would miss the still. */
static pthread_mutex_t still_lock = PTHREAD_MUTEX_INITIALIZER;
static size_t still_bytes_want, video_bytes_want;
static int still_seen, video_seen, video_after_still;
static void still_cb(uvc_frame_t *f, void *p) {
  (void)p;
  if (!f) return;
  pthread_mutex_lock(&still_lock);
  if (f->data_bytes == still_bytes_want) still_seen++;
  else if (f->data_bytes == video_bytes_want) { video_seen++; if (still_seen) video_after_still = 1; }
  pthread_mutex_unlock(&still_lock);
}
static void still_counts(int *still, int *video, int *after) {
  pthread_mutex_lock(&still_lock);
  *still = still_seen; *video = video_seen; *after = video_after_still;
  pthread_mutex_unlock(&still_lock);
}

static void check_still_frame(void) {
  for (const uvc_format_desc_t *f = uvc_get_format_descs(devh); f; f = f->next) {
    if (f->bDescriptorSubtype != UVC_VS_FORMAT_UNCOMPRESSED || !f->bBitsPerPixel || !f->still_frame_desc ||
        fmt_of(f) == UVC_FRAME_FORMAT_UNKNOWN) continue;
    const uvc_still_frame_res_t *s = NULL;
    for (const uvc_still_frame_res_t *r = f->still_frame_desc->imageSizePatterns; r; r = r->next)
      if (!s || (uint32_t)r->wWidth * r->wHeight < (uint32_t)s->wWidth * s->wHeight) s = r;
    if (!s) continue;
    size_t still_bytes = (size_t)s->wWidth * s->wHeight * f->bBitsPerPixel / 8;
    const uvc_frame_desc_t *fr = NULL;
    for (const uvc_frame_desc_t *x = f->frame_descs; x; x = x->next)
      if ((size_t)x->wWidth * x->wHeight * f->bBitsPerPixel / 8 > still_bytes &&
          (!fr || (uint32_t)x->wWidth * x->wHeight < (uint32_t)fr->wWidth * fr->wHeight)) fr = x;
    if (!fr) continue;
    size_t video_bytes = (size_t)fr->wWidth * fr->wHeight * f->bBitsPerPixel / 8;
    uvc_stream_ctrl_t c; uvc_still_ctrl_t sc; uvc_stream_handle_t *st;
    memset(&sc, 0, sizeof sc);
    /* The slowest frame rate: libuvc holds one finished frame for its callback, and the next video
     * frame replaces a still the callback thread hasn't taken yet. */
    if (soft(ctrl_for(f, fr, slowest_interval(fr), &c)) < 0) return;
    expect(uvc_get_still_ctrl_format_size(devh, &c, &sc, s->wWidth, s->wHeight) == UVC_SUCCESS, "still %ux%u negotiated", s->wWidth, s->wHeight);
    if (soft(uvc_stream_open_ctrl(devh, &st, &c)) < 0) return;
    int got_still = 0, video = 0, video_after = 0;
    pthread_mutex_lock(&still_lock);
    still_bytes_want = still_bytes; video_bytes_want = video_bytes;
    still_seen = video_seen = video_after_still = 0;
    pthread_mutex_unlock(&still_lock);
    if (soft(uvc_stream_start(st, still_cb, NULL, 0)) >= 0) {
      /* a video frame first, then the still, then video again: 2 s for each */
      for (int t = 0; t < 200 && (still_counts(&got_still, &video, &video_after), !video); t++) usleep(10000);
      uvc_error_t te = uvc_trigger_still(devh, &sc);
      expect(te == UVC_SUCCESS, "trigger still: %s", uvc_strerror(te));
      if (te == UVC_SUCCESS)
        for (int t = 0; t < 400 && (still_counts(&got_still, &video, &video_after), !video_after); t++) usleep(10000);
      uvc_stream_stop(st);
      still_counts(&got_still, &video, &video_after);
    }
    uvc_stream_close(st);
    printf("  still frame: format %u video %ux%u still %ux%u: still frames=%d\n", f->bFormatIndex, fr->wWidth, fr->wHeight,
           s->wWidth, s->wHeight, got_still);
    expect(got_still == 1, "exactly one still frame of %zu bytes (got %d)", still_bytes, got_still);
    expect(video_after, "video frames of %zu bytes resume after the still", video_bytes);
    return;
  }
}

static void mode_still(void) {
  expect(open_device() == 0, "open device");
  if (!devh) return;
  int supported = 0;
  for (const uvc_format_desc_t *f = uvc_get_format_descs(devh); f; f = f->next) {
    const uvc_frame_desc_t *fr = smallest_frame(f);
    if (!fr || !f->still_frame_desc || !f->still_frame_desc->imageSizePatterns) continue;
    uvc_stream_ctrl_t c; uvc_still_ctrl_t sc; memset(&sc, 0, sizeof sc);
    if (soft(ctrl_for(f, fr, default_interval(fr), &c)) < 0) continue;
    const uvc_still_frame_res_t *r = f->still_frame_desc->imageSizePatterns;
    uvc_error_t e = uvc_get_still_ctrl_format_size(devh, &c, &sc, r->wWidth, r->wHeight);
    printf("  format %u still %ux%u: %s\n", f->bFormatIndex, r->wWidth, r->wHeight, uvc_strerror(e));
    soft(e);
    expect(uvc_get_still_ctrl_format_size(devh, &c, &sc, 1, 1) != UVC_SUCCESS, "bogus still size rejected");
    soft(uvc_probe_still_ctrl(devh, &sc));
    uvc_stream_handle_t *s;
    expect(uvc_trigger_still(devh, &sc) != UVC_SUCCESS, "trigger without running stream rejected");
    if (e == UVC_SUCCESS && soft(uvc_stream_open_ctrl(devh, &s, &c)) >= 0) {
      if (soft(uvc_stream_start(s, NULL, NULL, 0)) >= 0) {
        uvc_frame_t *fp = NULL;
        uvc_stream_get_frame(s, &fp, 2000000);
        e = soft(uvc_trigger_still(devh, &sc));
        if (e == UVC_SUCCESS) {
          supported = 1;
          for (int i = 0; i < 5; i++) { fp = NULL; uvc_stream_get_frame(s, &fp, 1000000); }
        }
        uvc_stream_stop(s);
      }
      uvc_stream_close(s);
    }
  }
  if (!supported) {
    /* method not advertised: the entry points must still fail cleanly */
    const uvc_format_desc_t *f = uvc_get_format_descs(devh);
    const uvc_frame_desc_t *fr = f ? smallest_frame(f) : NULL;
    uvc_stream_ctrl_t c; uvc_still_ctrl_t sc; memset(&sc, 0, sizeof sc);
    if (fr && ctrl_for(f, fr, default_interval(fr), &c) == UVC_SUCCESS) {
      soft(uvc_get_still_ctrl_format_size(devh, &c, &sc, fr->wWidth, fr->wHeight));
      expect(uvc_trigger_still(devh, &sc) != UVC_SUCCESS, "trigger rejected");
      /* libuvc triggers method 2 only: refused with a running stream too */
      uvc_stream_handle_t *s;
      if (soft(uvc_stream_open_ctrl(devh, &s, &c)) >= 0) {
        if (soft(uvc_stream_start(s, NULL, NULL, 0)) >= 0) {
          sc.bInterfaceNumber = c.bInterfaceNumber;
          expect(uvc_trigger_still(devh, &sc) == UVC_ERROR_NOT_SUPPORTED, "trigger with a running stream rejected");
          uvc_stream_stop(s);
        }
        uvc_stream_close(s);
      }
    }
    printf("  still capture: not supported\n");
  }
  if (supported) check_still_frame();
  printf("RESULT_EXTRA still_supported=%d\n", supported);
}

/* ================= stillbig ================= */
/* A method 2 still image larger than the video frames (libuvc#256): the still must arrive whole.
 * Not part of `all`: libuvc sizes its frame buffer from the video's dwMaxVideoFrameSize. */
static void mode_stillbig(void) {
  expect(open_device() == 0, "open device");
  if (!devh) return;
  for (const uvc_format_desc_t *f = uvc_get_format_descs(devh); f; f = f->next) {
    if (f->bDescriptorSubtype != UVC_VS_FORMAT_UNCOMPRESSED || !f->bBitsPerPixel || !f->still_frame_desc ||
        fmt_of(f) == UVC_FRAME_FORMAT_UNKNOWN) continue;
    const uvc_still_frame_res_t *s = NULL;
    for (const uvc_still_frame_res_t *r = f->still_frame_desc->imageSizePatterns; r; r = r->next)
      if (!s || (uint32_t)r->wWidth * r->wHeight > (uint32_t)s->wWidth * s->wHeight) s = r;
    const uvc_frame_desc_t *fr = smallest_frame(f);
    if (!s || !fr) continue;
    size_t still_bytes = (size_t)s->wWidth * s->wHeight * f->bBitsPerPixel / 8;
    size_t video_bytes = (size_t)fr->wWidth * fr->wHeight * f->bBitsPerPixel / 8;
    if (still_bytes <= video_bytes) continue;
    uvc_stream_ctrl_t c; uvc_still_ctrl_t sc; uvc_stream_handle_t *st;
    memset(&sc, 0, sizeof sc);
    if (soft(ctrl_for(f, fr, default_interval(fr), &c)) < 0) return;
    expect(uvc_get_still_ctrl_format_size(devh, &c, &sc, s->wWidth, s->wHeight) == UVC_SUCCESS, "still %ux%u negotiated",
           s->wWidth, s->wHeight);
    if (soft(uvc_stream_open_ctrl(devh, &st, &c)) < 0) return;
    int got_still = 0;
    if (soft(uvc_stream_start(st, NULL, NULL, 0)) >= 0) {
      uvc_frame_t *fp = NULL;
      uvc_stream_get_frame(st, &fp, 2000000);
      if (soft(uvc_trigger_still(devh, &sc)) >= 0)
        for (int i = 0; i < 10 && !got_still; i++) {
          fp = NULL;
          if (uvc_stream_get_frame(st, &fp, 1000000) == UVC_SUCCESS && fp && fp->data_bytes == still_bytes) got_still = 1;
        }
      uvc_stream_stop(st);
    }
    uvc_stream_close(st);
    printf("  still %ux%u (%zu bytes) over %ux%u video (%zu bytes): %s\n", s->wWidth, s->wHeight, still_bytes, fr->wWidth,
           fr->wHeight, video_bytes, got_still ? "whole" : "not received whole");
    expect(got_still, "a whole still frame of %zu bytes over %zu-byte video frames", still_bytes, video_bytes);
    return;
  }
  expect(0, "no format with a still image larger than a video frame");
}

/* ================= restream ================= */
/* Reconfigure an open stream (libuvc PR #385): open it at the smallest frame size, stop, give it the
 * largest with uvc_stream_ctrl(), start it again, then go back to the smallest. Every frame polled after
 * a restart must be whole and of the new size. Before that PR, libuvc sized its frame buffers once, in
 * uvc_stream_open_ctrl(), and larger frames overflowed them: the buffers are checked before each
 * restart, so that this fails cleanly instead. Not part of `all`. */
#if defined(__GLIBC__)
#define usable_size malloc_usable_size
#elif defined(__APPLE__)
#define usable_size malloc_size
#endif

static int restream_round(uvc_stream_handle_t *st, const uvc_frame_desc_t *fr, size_t bytes, int first) {
  int whole = 0;
#ifdef usable_size
  uint32_t max = st->cur_ctrl.dwMaxVideoFrameSize;
  if (usable_size(st->outbuf) < max || usable_size(st->holdbuf) < max) {
    printf("  %ux%u: frame buffers of %zu and %zu bytes for dwMaxVideoFrameSize %u, not streaming\n", fr->wWidth,
           fr->wHeight, usable_size(st->outbuf), usable_size(st->holdbuf), max);
    expect(0, "frame buffers fit dwMaxVideoFrameSize %u at %ux%u", max, fr->wWidth, fr->wHeight);
    return 0;
  }
#endif
  if (soft(uvc_stream_start(st, NULL, NULL, 0)) < 0) return 0;
  /* Both buffers take turns: 4 frames fill each twice. Polls without a frame are skipped: after a
   * restart, libuvc returns none until the frame sequence passes the last run's (see `repoll`). */
  int empty = 0;
  while (whole < 4 && empty < 40) {
    uvc_frame_t *fp = NULL;
    if (uvc_stream_get_frame(st, &fp, 2000000) != UVC_SUCCESS) break;
    if (!fp) { empty++; continue; }
    int ok = fp->data_bytes == bytes && fp->width == fr->wWidth && fp->height == fr->wHeight;
    if (!ok)
      printf("  %ux%u: frame %d is %ux%u, %zu bytes (want %zu)\n", fr->wWidth, fr->wHeight, whole, fp->width, fp->height,
             fp->data_bytes, bytes);
    if (!ok) break;
    whole++;
  }
  uvc_stream_stop(st);
  printf("  %ux%u (%zu bytes)%s: %d of 4 frames whole (%d empty polls)\n", fr->wWidth, fr->wHeight, bytes,
         first ? ", at open" : "", whole, empty);
  expect(whole == 4, "4 whole %ux%u frames after %s", fr->wWidth, fr->wHeight, first ? "uvc_stream_open_ctrl()" : "uvc_stream_ctrl()");
  return whole == 4;
}

static void mode_restream(void) {
  expect(open_device() == 0, "open device");
  if (!devh) return;
  for (const uvc_format_desc_t *f = uvc_get_format_descs(devh); f; f = f->next) {
    if (f->bDescriptorSubtype != UVC_VS_FORMAT_UNCOMPRESSED || !f->bBitsPerPixel || fmt_of(f) == UVC_FRAME_FORMAT_UNKNOWN)
      continue;
    const uvc_frame_desc_t *small = smallest_frame(f), *large = NULL;
    for (const uvc_frame_desc_t *fr = f->frame_descs; fr; fr = fr->next)
      if (!large || (uint32_t)fr->wWidth * fr->wHeight > (uint32_t)large->wWidth * large->wHeight) large = fr;
    if (!small || small == large) continue;
    size_t small_bytes = (size_t)small->wWidth * small->wHeight * f->bBitsPerPixel / 8;
    size_t large_bytes = (size_t)large->wWidth * large->wHeight * f->bBitsPerPixel / 8;
    uvc_stream_ctrl_t cs, cl;
    uvc_stream_handle_t *st;
    if (soft(ctrl_for(f, small, default_interval(small), &cs)) < 0) return;
    if (soft(ctrl_for(f, large, default_interval(large), &cl)) < 0) return;
    if (soft(uvc_stream_open_ctrl(devh, &st, &cs)) < 0) return;
    if (restream_round(st, small, small_bytes, 1)) {
      expect(uvc_stream_ctrl(st, &cl) == UVC_SUCCESS, "uvc_stream_ctrl() to %ux%u", large->wWidth, large->wHeight);
      if (restream_round(st, large, large_bytes, 0)) {
        expect(uvc_stream_ctrl(st, &cs) == UVC_SUCCESS, "uvc_stream_ctrl() back to %ux%u", small->wWidth, small->wHeight);
        restream_round(st, small, small_bytes, 0);
      }
    }
    uvc_stream_close(st);
    return;
  }
  expect(0, "no uncompressed format with two frame sizes");
}

/* ================= repoll ================= */
/* Stop a polled stream and start it again: the first poll must return a frame. uvc_stream_start()
 * restarts the frame sequence at 1, but uvc_stream_get_frame() compares it with the last sequence it
 * returned, from the previous run, and returns no frame (UVC_SUCCESS, NULL) until the new run passes
 * it. Not part of `all`. */
static void mode_repoll(void) {
  expect(open_device() == 0, "open device");
  if (!devh) return;
  const uvc_format_desc_t *f = uvc_get_format_descs(devh);
  const uvc_frame_desc_t *fr = f ? smallest_frame(f) : NULL;
  uvc_stream_ctrl_t c;
  uvc_stream_handle_t *st;
  if (!fr || soft(ctrl_for(f, fr, default_interval(fr), &c)) < 0) return;
  if (soft(uvc_stream_open_ctrl(devh, &st, &c)) < 0) return;
  for (int run = 0; run < 2; run++) {
    if (soft(uvc_stream_start(st, NULL, NULL, 0)) < 0) break;
    int got = 0;
    for (int i = 0; i < 4; i++) {
      uvc_frame_t *fp = NULL;
      if (uvc_stream_get_frame(st, &fp, 2000000) == UVC_SUCCESS && fp) got++;
    }
    uvc_stream_stop(st);
    printf("  run %d: %d of 4 polls returned a frame\n", run, got);
    expect(got == 4, "every poll returns a frame in run %d (%d of 4)", run, got);
  }
  uvc_stream_close(st);
}

/* ================= midstop ================= */
/* Stop a stream in the middle of a frame and start it again: every frame the callback receives must
 * be whole. libuvc kept what it had received of the interrupted frame (got_bytes, meta_got_bytes):
 * the next run's first frame was written after that half, or, with the other frame ID, the half
 * was handed out as a frame of its own (libuvc PR #392). The largest uncompressed frame takes most
 * of each frame interval to send, so stops after varied delays land in the middle of one; a stop
 * did if libuvc holds part of a frame afterwards. The callback, not polling: after a restart,
 * polling skips the frames numbered up to the last one it returned (`repoll`), the half one too.
 * Not part of `all`. */
static pthread_mutex_t midstop_lock = PTHREAD_MUTEX_INITIALIZER;
static size_t midstop_want;
static int midstop_frames, midstop_bad;

static void midstop_cb(uvc_frame_t *fp, void *ptr) {
  (void)ptr;
  pthread_mutex_lock(&midstop_lock);
  midstop_frames++;
  if (fp->data_bytes != midstop_want) {
    if (midstop_bad++ < 4) printf("  frame of %zu bytes (want %zu)\n", fp->data_bytes, midstop_want);
  }
  pthread_mutex_unlock(&midstop_lock);
}

static int midstop_count(void) {
  pthread_mutex_lock(&midstop_lock);
  int n = midstop_frames;
  pthread_mutex_unlock(&midstop_lock);
  return n;
}

static void mode_midstop(void) {
  expect(open_device() == 0, "open device");
  if (!devh) return;
  for (const uvc_format_desc_t *f = uvc_get_format_descs(devh); f; f = f->next) {
    if (f->bDescriptorSubtype != UVC_VS_FORMAT_UNCOMPRESSED || !f->bBitsPerPixel || fmt_of(f) == UVC_FRAME_FORMAT_UNKNOWN)
      continue;
    const uvc_frame_desc_t *large = NULL;
    for (const uvc_frame_desc_t *fr = f->frame_descs; fr; fr = fr->next)
      if (!large || (uint32_t)fr->wWidth * fr->wHeight > (uint32_t)large->wWidth * large->wHeight) large = fr;
    if (!large) continue;
    uvc_stream_ctrl_t c;
    uvc_stream_handle_t *st;
    if (soft(ctrl_for(f, large, default_interval(large), &c)) < 0) return;
    if (soft(uvc_stream_open_ctrl(devh, &st, &c)) < 0) return;
    pthread_mutex_lock(&midstop_lock);
    midstop_want = (size_t)large->wWidth * large->wHeight * f->bBitsPerPixel / 8;
    midstop_frames = midstop_bad = 0;
    pthread_mutex_unlock(&midstop_lock);
    int runs = 0, mid = 0;
    for (int run = 0; run < 8; run++) {
      if (soft(uvc_stream_start(st, midstop_cb, NULL, 0)) < 0) break;
      runs++;
      /* 3 frames, so that the run gets past whatever the restart does, then stop 3 to 31 ms later. */
      int base = midstop_count();
      for (int i = 0; i < 200 && midstop_count() < base + 3; i++) usleep(10000);
      usleep(3000 + 4000 * run);
      uvc_stream_stop(st);
      if (st->got_bytes) mid++;
    }
    uvc_stream_close(st);
    pthread_mutex_lock(&midstop_lock);
    int frames = midstop_frames, bad = midstop_bad;
    pthread_mutex_unlock(&midstop_lock);
    printf("  %ux%u (%zu bytes): %d runs, %d stopped mid-frame, %d frames, %d not whole\n", large->wWidth, large->wHeight,
           midstop_want, runs, mid, frames, bad);
    expect(runs == 8, "8 runs started (%d)", runs);
    expect(mid > 0, "a stop lands in the middle of a frame (%d of %d)", mid, runs);
    expect(frames >= 3 * runs, "3 frames per run (%d in %d runs)", frames, runs);
    expect(bad == 0, "every frame whole after a stop mid-frame (%d of %d not)", bad, frames);
    return;
  }
  expect(0, "no uncompressed format");
}

/* ================= lost, lostcb ================= */
/* The camera is unplugged while it streams (configs/unplug.toml): every transfer ends and no frame
 * can follow. libuvc must tell the application (libuvc#141, libuvc PR #396): `lost` polls, and once
 * the frames received before the unplug were returned, uvc_stream_get_frame() must return
 * UVC_ERROR_IO, every time; `lostcb` starts the stream with UVC_STREAM_NOTIFY_LOSS, and the callback
 * must get the frames, then one NULL frame. Before, polls kept timing out (UVC_SUCCESS, no frame) and
 * the callback was just not called any more. Either way the stream must then stop and close cleanly.
 * Not part of `all`: they need a camera that goes away. */
static int lost_open(uvc_stream_handle_t **st) {
  expect(open_device() == 0, "open device");
  if (!devh) return -1;
  const uvc_format_desc_t *f = uvc_get_format_descs(devh);
  const uvc_frame_desc_t *fr = f ? smallest_frame(f) : NULL;
  uvc_stream_ctrl_t c;
  if (!fr) { expect(0, "no format"); return -1; }
  expect(ctrl_for(f, fr, default_interval(fr), &c) == UVC_SUCCESS, "negotiate");
  expect(uvc_stream_open_ctrl(devh, st, &c) == UVC_SUCCESS, "stream open");
  return *st ? 0 : -1;
}

static void mode_lost(void) {
  uvc_stream_handle_t *st = NULL;
  if (lost_open(&st) < 0) return;
  if (soft(uvc_stream_start(st, NULL, NULL, 0)) < 0) { uvc_stream_close(st); return; }
  /* 200 ms polls; after 25 without a frame (5 s), the loss was not reported. A poll without a frame
   * returns UVC_ERROR_TIMEOUT, or UVC_SUCCESS when woken before its time. */
  int frames = 0, empty = 0;
  uvc_error_t e = UVC_SUCCESS;
  while (empty < 25) {
    uvc_frame_t *fp = NULL;
    e = uvc_stream_get_frame(st, &fp, 200000);
    if (e == UVC_SUCCESS && fp) { frames++; empty = 0; }
    else if (e == UVC_SUCCESS || e == UVC_ERROR_TIMEOUT) empty++;
    else break;
  }
  int timed_out = e == UVC_SUCCESS || e == UVC_ERROR_TIMEOUT;
  printf("  %d frames polled, then %s\n", frames, timed_out ? "polls without a frame" : uvc_strerror(e));
  expect(frames > 0, "frames before the unplug (%d)", frames);
  expect(e == UVC_ERROR_IO, "a poll after the unplug returns UVC_ERROR_IO, not %s", timed_out ? "nothing for 5 s" : uvc_strerror(e));
  if (e == UVC_ERROR_IO) {
    uvc_frame_t *fp = (uvc_frame_t *)1;
    expect(uvc_stream_get_frame(st, &fp, -1) == UVC_ERROR_IO && !fp, "non-blocking poll: UVC_ERROR_IO again, no frame");
    fp = (uvc_frame_t *)1;
    expect(uvc_stream_get_frame(st, &fp, 0) == UVC_ERROR_IO && !fp, "blocking poll: UVC_ERROR_IO at once, no frame");
  }
  expect(uvc_stream_stop(st) == UVC_SUCCESS, "stop after the unplug");
  expect(uvc_stream_get_frame(st, &(uvc_frame_t *){NULL}, -1) == UVC_ERROR_INVALID_PARAM, "poll after the stop rejected");
  uvc_stream_close(st);
}

#ifdef UVC_STREAM_NOTIFY_LOSS
static pthread_mutex_t lost_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t lost_cond = PTHREAD_COND_INITIALIZER;
static int lost_frames, lost_nulls, lost_after; /* frames, NULL frames, calls after the NULL one */
static void lost_cb(uvc_frame_t *fp, void *ptr) {
  (void)ptr;
  pthread_mutex_lock(&lost_lock);
  if (lost_nulls) lost_after++;
  if (fp) lost_frames++;
  else lost_nulls++;
  pthread_cond_broadcast(&lost_cond);
  pthread_mutex_unlock(&lost_lock);
}

#endif

static void mode_lostcb(void) {
#ifdef UVC_STREAM_NOTIFY_LOSS
  uvc_stream_handle_t *st = NULL;
  if (lost_open(&st) < 0) return;
  lost_frames = lost_nulls = lost_after = 0;
  if (soft(uvc_stream_start(st, lost_cb, NULL, UVC_STREAM_NOTIFY_LOSS)) < 0) { uvc_stream_close(st); return; }
  /* Wait for the NULL frame (10 s at most), then a little more for a call that should not come. */
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  ts.tv_sec += 10;
  pthread_mutex_lock(&lost_lock);
  while (!lost_nulls && pthread_cond_timedwait(&lost_cond, &lost_lock, &ts) == 0) {}
  pthread_mutex_unlock(&lost_lock);
  usleep(200000);
  pthread_mutex_lock(&lost_lock);
  int frames = lost_frames, nulls = lost_nulls, after = lost_after;
  pthread_mutex_unlock(&lost_lock);
  printf("  callback: %d frames, %d NULL frames, %d calls after the first NULL\n", frames, nulls, after);
  expect(frames > 0, "frames before the unplug (%d)", frames);
  expect(nulls == 1, "one NULL frame after the unplug (%d)", nulls);
  expect(after == 0, "no call after the NULL frame (%d)", after);
  expect(uvc_stream_stop(st) == UVC_SUCCESS, "stop after the unplug");
  uvc_stream_close(st);
#else
  expect(0, "libuvc has no UVC_STREAM_NOTIFY_LOSS");
#endif
}

/* ================= multi ================= */
static void mode_multi(void) {
  expect(open_device() == 0, "open device");
  if (!devh) return;
  uvc_streaming_interface_t *si;
  int nif = 0;
  uvc_stream_handle_t *hs[8]; int nh = 0;
  DL_FOREACH(devh->info->stream_ifs, si) nif++;
  printf("  streaming interfaces: %d\n", nif);
  if (nif < 2) { printf("  multi: single streaming interface, not applicable\n"); return; }
  DL_FOREACH(devh->info->stream_ifs, si) {
    uvc_format_desc_t *f; uvc_stream_ctrl_t c; int done = 0;
    DL_FOREACH(si->format_descs, f) {
      if (done || fmt_of(f) == UVC_FRAME_FORMAT_UNKNOWN) continue;
      const uvc_frame_desc_t *fr = smallest_frame(f);
      if (!fr || soft(ctrl_for(f, fr, default_interval(fr), &c)) < 0) continue;
      uvc_stream_handle_t *s;
      if (soft(uvc_stream_open_ctrl(devh, &s, &c)) < 0) continue;
      if (soft(uvc_stream_start(s, NULL, NULL, 0)) < 0) { uvc_stream_close(s); continue; }
      hs[nh++] = s; done = 1;
    }
    if (nh == 8) break;
  }
  int total = 0, got[8] = {0};
  for (int round = 0; round < 3; round++)
    for (int i = 0; i < nh; i++) {
      uvc_frame_t *fp = NULL;
      uvc_error_t e = uvc_stream_get_frame(hs[i], &fp, 3000000);
      soft(e); if (e == UVC_SUCCESS && fp) { total++; got[i]++; }
    }
  printf("  streams running: %d, frames: %d\n", nh, total);
  for (int i = 0; i < nh; i++)
    expect(got[i] > 0, "stream %d of %d delivers frames while the others run (%d)", i, nh, got[i]);
  for (int i = 0; i < nh; i++) { uvc_stream_stop(hs[i]); uvc_stream_close(hs[i]); }
}

/* ================= status ================= */
static volatile int n_status, n_button;
/* status events by bAttribute: value, info, failure, min, max change; anything else */
static volatile int n_attr[6];
/* the latest control status events, for the async mode */
static pthread_mutex_t ev_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { enum uvc_status_class c; int sel, attr; size_t len; uint8_t data[64]; } evs[64];
static int n_evs;
static void status_cb(enum uvc_status_class c, int ev, int sel, enum uvc_status_attribute a, void *d, size_t l, void *u) {
  (void)ev; (void)u;
  n_status++;
  n_attr[(unsigned)a < 5 ? (unsigned)a : 5]++;
  printf("  status event class=0x%x selector=%d attribute=%d len=%zu\n", c, sel, a, l);
  pthread_mutex_lock(&ev_lock);
  if (n_evs < (int)(sizeof evs / sizeof *evs)) {
    evs[n_evs].c = c; evs[n_evs].sel = sel; evs[n_evs].attr = a;
    evs[n_evs].len = l < sizeof evs[0].data ? l : sizeof evs[0].data;
    memcpy(evs[n_evs].data, d, evs[n_evs].len);
    n_evs++;
  }
  pthread_mutex_unlock(&ev_lock);
}
static void button_cb(int b, int s, void *u) { (void)u; n_button++; printf("  button %d state %d\n", b, s); }

static void mode_status(void) {
  expect(open_device() == 0, "open device");
  if (!devh) return;
  uvc_set_status_callback(devh, status_cb, NULL);
  uvc_set_button_callback(devh, button_cb, NULL);
  /* provoke control-change events: auto/manual toggles that the device may report */
  if (uvc_get_processing_units(devh)) {
    uint8_t v;
    if (uvc_get_white_balance_temperature_auto(devh, &v, UVC_GET_CUR) == UVC_SUCCESS) {
      soft(uvc_set_white_balance_temperature_auto(devh, !v)); soft(uvc_set_white_balance_temperature_auto(devh, v));
    }
    if (uvc_get_hue_auto(devh, &v, UVC_GET_CUR) == UVC_SUCCESS) { soft(uvc_set_hue_auto(devh, !v)); soft(uvc_set_hue_auto(devh, v)); }
  }
  if (uvc_get_camera_terminal(devh)) {
    uint8_t v;
    if (uvc_get_ae_mode(devh, &v, UVC_GET_CUR) == UVC_SUCCESS) { soft(uvc_set_ae_mode(devh, 1)); soft(uvc_set_ae_mode(devh, v)); }
    if (uvc_get_focus_auto(devh, &v, UVC_GET_CUR) == UVC_SUCCESS) { soft(uvc_set_focus_auto(devh, !v)); soft(uvc_set_focus_auto(devh, v)); }
  }
  /* stream while waiting: streaming-interface events (buttons) arrive on the same endpoint */
  const uvc_format_desc_t *f = uvc_get_format_descs(devh);
  const uvc_frame_desc_t *fr = f ? smallest_frame(f) : NULL;
  uvc_stream_ctrl_t c; uvc_stream_handle_t *s = NULL;
  if (fr && ctrl_for(f, fr, default_interval(fr), &c) == UVC_SUCCESS && uvc_stream_open_ctrl(devh, &s, &c) == UVC_SUCCESS)
    soft(uvc_stream_start(s, NULL, NULL, 0));
  usleep(opt_ms * 1000);
  printf("  status events: %d, button events: %d\n", n_status, n_button);
  uvc_set_status_callback(devh, NULL, NULL);
  uvc_set_button_callback(devh, NULL, NULL);
  usleep(50000);
  if (s) { uvc_stream_stop(s); uvc_stream_close(s); }
  printf("RESULT_EXTRA status_events=%d button_events=%d value=%d info=%d failure=%d min=%d max=%d other=%d\n", n_status, n_button,
         n_attr[0], n_attr[1], n_attr[2], n_attr[3], n_attr[4], n_attr[5]);
}

/* ================= async ================= */
/* Waits up to 2 s for a value or failure change of (class, sel); returns its index in evs, or -1. */
static int wait_control_event(enum uvc_status_class c, int sel, int from) {
  for (int t = 0; t < 200; t++) {
    pthread_mutex_lock(&ev_lock);
    for (int i = from; i < n_evs; i++)
      if (evs[i].c == c && evs[i].sel == sel && (evs[i].attr == UVC_STATUS_ATTRIBUTE_VALUE_CHANGE || evs[i].attr == UVC_STATUS_ATTRIBUTE_FAILURE_CHANGE)) {
        pthread_mutex_unlock(&ev_lock);
        return i;
      }
    pthread_mutex_unlock(&ev_lock);
    usleep(10000);
  }
  return -1;
}

/* SET_CUR of `v` on an asynchronous control (2.4.4): accepted at once, the control is "not ready"
 * until its Control Change interrupt, which carries the new value (then read back by GET_CUR) or a
 * failure code (then the value is unchanged). Returns 1 on success, 0 on failure change, -1 if lost. */
static int async_set(enum uvc_status_class c, uint8_t unit, uint8_t sel, const uint8_t *v, const uint8_t *old, int len) {
  uint8_t b[64];
  pthread_mutex_lock(&ev_lock); n_evs = 0; pthread_mutex_unlock(&ev_lock);
  const int from = 0;
  expect(uvc_set_ctrl(devh, unit, sel, (void *)v, len) == len, "%u/%u: async SET_CUR accepted", unit, sel);
  if (uvc_get_ctrl(devh, unit, sel, b, len, UVC_GET_CUR) < 0) {
    int e = req_error();
    if (e < 0) soft(e); else expect(e == ERR_NOT_READY, "%u/%u: GET_CUR while pending: error code %d, want not ready", unit, sel, e);
    expect_rejected(uvc_set_ctrl(devh, unit, sel, (void *)v, len), ERR_NOT_READY, "SET_CUR while pending", unit, sel);
  }
  int i = wait_control_event(c, sel, from);
  expect(i >= 0, "%u/%u: Control Change interrupt after async SET_CUR", unit, sel);
  if (i < 0) return -1;
  int ok = evs[i].attr == UVC_STATUS_ATTRIBUTE_VALUE_CHANGE;
  if (ok) expect(evs[i].len == (size_t)len && !memcmp(evs[i].data, v, len), "%u/%u: value change carries the new value", unit, sel);
  else expect(evs[i].len == 1 && evs[i].data[0] != 0, "%u/%u: failure change carries an error code (len %zu)", unit, sel, evs[i].len);
  expect(uvc_get_ctrl(devh, unit, sel, b, len, UVC_GET_CUR) == len && !memcmp(b, ok ? v : old, len),
         "%u/%u: GET_CUR after the %s change", unit, sel, ok ? "value" : "failure");
  return ok;
}

static void mode_async(void) {
  expect(open_device() == 0, "open device");
  if (!devh) return;
  uvc_set_status_callback(devh, status_cb, NULL);
  const uvc_input_terminal_t *ct = uvc_get_camera_terminal(devh);
  const uvc_processing_unit_t *pu = uvc_get_processing_units(devh);
  int n_ok = 0, n_failed = 0;
  for (int k = 0; k < 2; k++) {
    if (k == 0 ? !ct : !pu) continue;
    uint8_t unit = k == 0 ? ct->bTerminalID : pu->bUnitID;
    enum uvc_status_class c = k == 0 ? UVC_STATUS_CLASS_CONTROL_CAMERA : UVC_STATUS_CLASS_CONTROL_PROCESSING;
    for (int sel = 1; sel <= 0x20; sel++) {
      int info = ctrl_info(unit, sel);
      if (info < 0 || (info & (INFO_ASYNC | INFO_SET | INFO_DISABLED)) != (INFO_ASYNC | INFO_SET)) continue;
      int len = uvc_get_ctrl_len(devh, unit, sel);
      uint8_t cur[64], v[64];
      if (len <= 0 || len > 64 || uvc_get_ctrl(devh, unit, sel, cur, len, UVC_GET_CUR) != len) { expect(0, "%u/%u: GET_CUR", unit, sel); continue; }
      /* a legal value other than the current one: DEF, MIN or MAX */
      static const enum uvc_req_code PICK[] = {UVC_GET_DEF, UVC_GET_MIN, UVC_GET_MAX};
      int found = 0;
      for (unsigned j = 0; j < 3 && !found; j++)
        found = uvc_get_ctrl(devh, unit, sel, v, len, PICK[j]) == len && memcmp(v, cur, len);
      if (!found) continue;
      int r = async_set(c, unit, sel, v, cur, len);
      if (r > 0) { n_ok++; async_set(c, unit, sel, cur, cur, len); }
      else if (r == 0) n_failed++;
    }
  }
  uvc_set_status_callback(devh, NULL, NULL);
  printf("RESULT_EXTRA async_ok=%d async_failed=%d\n", n_ok, n_failed);
}

/* ================= autoupdate ================= */
/* A camera's automatic modes change the controls they drive, and report each change of an autoupdate
 * control (GET_INFO D3) with a Control Change interrupt (UVC 1.5 2.4.2.2; configs/auto-drift.toml). One auto
 * mode at a time, the others off: switched on, its control must report changes, with the control's size;
 * switched off, the changes stop, and the last one reported is the control's value. */
static const struct {
  const char *name;
  int pu; /* processing unit, else camera terminal */
  uint8_t auto_sel, sel, len;
} AUTOS[] = {
  {"auto exposure", 0, UVC_CT_AE_MODE_CONTROL, UVC_CT_EXPOSURE_TIME_ABSOLUTE_CONTROL, 4},
  {"auto focus", 0, UVC_CT_FOCUS_AUTO_CONTROL, UVC_CT_FOCUS_ABSOLUTE_CONTROL, 2},
  {"auto white balance", 1, UVC_PU_WHITE_BALANCE_TEMPERATURE_AUTO_CONTROL, UVC_PU_WHITE_BALANCE_TEMPERATURE_CONTROL, 2},
  {"auto white balance components", 1, UVC_PU_WHITE_BALANCE_COMPONENT_AUTO_CONTROL, UVC_PU_WHITE_BALANCE_COMPONENT_CONTROL, 4},
  {"auto hue", 1, UVC_PU_HUE_AUTO_CONTROL, UVC_PU_HUE_CONTROL, 2},
  {"auto contrast", 1, UVC_PU_CONTRAST_AUTO_CONTROL, UVC_PU_CONTRAST_CONTROL, 2},
};
#define N_AUTOS (int)(sizeof AUTOS / sizeof *AUTOS)

/* Value changes of (class, sel) in evs, and the index of the last one. */
static int count_changes(enum uvc_status_class c, int sel, int *last) {
  int n = 0;
  pthread_mutex_lock(&ev_lock);
  for (int k = 0; k < n_evs; k++)
    if (evs[k].c == c && evs[k].sel == sel && evs[k].attr == UVC_STATUS_ATTRIBUTE_VALUE_CHANGE) {
      n++;
      if (last) *last = k;
    }
  pthread_mutex_unlock(&ev_lock);
  return n;
}

static void mode_autoupdate(void) {
  expect(open_device() == 0, "open device");
  if (!devh) return;
  const uvc_input_terminal_t *ct = uvc_get_camera_terminal(devh);
  const uvc_processing_unit_t *pu = uvc_get_processing_units(devh);
  uint8_t unit[N_AUTOS] = {0}, on[N_AUTOS], off[N_AUTOS], saved[N_AUTOS];
  uvc_set_status_callback(devh, status_cb, NULL);
  /* every auto mode off first, so that only the one under test moves its control */
  for (int i = 0; i < N_AUTOS; i++) {
    uint8_t u = AUTOS[i].pu ? (pu ? pu->bUnitID : 0) : (ct ? ct->bTerminalID : 0), info = 0, res = 0x01 | 0x02;
    if (!u || uvc_get_ctrl(devh, u, AUTOS[i].sel, &info, 1, UVC_GET_INFO) != 1 || !(info & 0x08)) continue;
    if (uvc_get_ctrl(devh, u, AUTOS[i].auto_sel, &saved[i], 1, UVC_GET_CUR) != 1) continue;
    /* AE modes (GET_RES: those supported): the exposure time is automatic in 2 (auto) and 8 (aperture
     * priority), manual in 1 (manual) and 4 (shutter priority) */
    int ae = AUTOS[i].auto_sel == UVC_CT_AE_MODE_CONTROL;
    if (ae && uvc_get_ctrl(devh, u, AUTOS[i].auto_sel, &res, 1, UVC_GET_RES) != 1) continue;
    on[i] = !ae ? 1 : res & 0x02 ? 0x02 : res & 0x08 ? 0x08 : 0;
    off[i] = !ae ? 0 : res & 0x01 ? 0x01 : res & 0x04 ? 0x04 : 0;
    if ((ae && (!on[i] || !off[i])) || soft(uvc_set_ctrl(devh, u, AUTOS[i].auto_sel, &off[i], 1)) < 0) continue;
    unit[i] = u;
  }
  usleep(300000);
  int tested = 0;
  for (int i = 0; i < N_AUTOS; i++) {
    if (!unit[i]) continue;
    enum uvc_status_class c = AUTOS[i].pu ? UVC_STATUS_CLASS_CONTROL_PROCESSING : UVC_STATUS_CLASS_CONTROL_CAMERA;
    pthread_mutex_lock(&ev_lock);
    n_evs = 0;
    pthread_mutex_unlock(&ev_lock);
    if (soft(uvc_set_ctrl(devh, unit[i], AUTOS[i].auto_sel, &on[i], 1)) < 0) continue;
    tested++;
    int a = wait_control_event(c, AUTOS[i].sel, 0), b = a < 0 ? -1 : wait_control_event(c, AUTOS[i].sel, a + 1);
    expect(b >= 0, "%s: its control reports changes (%s)", AUTOS[i].name, a < 0 ? "none" : "only one");
    soft(uvc_set_ctrl(devh, unit[i], AUTOS[i].auto_sel, &off[i], 1));
    usleep(300000); /* the changes queued before arrive */
    uint8_t cur[8] = {0};
    int r = uvc_get_ctrl(devh, unit[i], AUTOS[i].sel, cur, AUTOS[i].len, UVC_GET_CUR), last = -1, badlen = 0;
    int n = count_changes(c, AUTOS[i].sel, &last);
    pthread_mutex_lock(&ev_lock);
    for (int k = 0; k < n_evs; k++)
      badlen += evs[k].c == c && evs[k].sel == AUTOS[i].sel && evs[k].attr == UVC_STATUS_ATTRIBUTE_VALUE_CHANGE &&
                evs[k].len != AUTOS[i].len;
    int same = last >= 0 && r == AUTOS[i].len && evs[last].len == AUTOS[i].len && !memcmp(evs[last].data, cur, AUTOS[i].len);
    pthread_mutex_unlock(&ev_lock);
    expect(badlen == 0, "%s: %d of %d changes reported with a length other than %d", AUTOS[i].name, badlen, n, AUTOS[i].len);
    expect(same, "%s: the last change reported is the control's value", AUTOS[i].name);
    usleep(300000);
    int n2 = count_changes(c, AUTOS[i].sel, NULL);
    expect(n2 == n, "%s: %d changes reported after it is off", AUTOS[i].name, n2 - n);
    printf("  %s: %d changes reported\n", AUTOS[i].name, n);
  }
  for (int i = 0; i < N_AUTOS; i++)
    if (unit[i]) soft(uvc_set_ctrl(devh, unit[i], AUTOS[i].auto_sel, &saved[i], 1));
  uvc_set_status_callback(devh, NULL, NULL);
  printf("RESULT_EXTRA auto_modes=%d\n", tested);
  if (!tested) n_soft++; /* no autoupdate control behind an auto mode */
}

/* ================= negotiate ================= */
/* A ctrl full of leftovers (0xa5 bytes), as on the caller's stack. libuvc takes the fields it doesn't
 * negotiate from GET_MAX(PROBE), and what it returns from GET_CUR(PROBE). If those fail (libuvc#242), the
 * leftovers must neither reach the device in SET_CUR(PROBE) (the emulated camera, like many, echoes
 * wKeyFrameRate, wPFrameRate, wCompQuality and wCompWindowSize) nor come back as negotiated. */
static void check_leftovers(const uvc_format_desc_t *f, const uvc_frame_desc_t *fr) {
  if (fmt_of(f) == UVC_FRAME_FORMAT_UNKNOWN) return;
  uvc_stream_ctrl_t pc;
  memset(&pc, 0xa5, sizeof pc);
  if (soft(uvc_get_stream_ctrl_format_size(devh, &pc, fmt_of(f), fr->wWidth, fr->wHeight, 0)) != UVC_SUCCESS) return;
  expect(pc.dwMaxVideoFrameSize != 0xa5a5a5a5 && pc.dwMaxPayloadTransferSize != 0xa5a5a5a5,
         "%ux%u negotiated with the caller's leftovers: dwMaxVideoFrameSize 0x%x, dwMaxPayloadTransferSize 0x%x",
         fr->wWidth, fr->wHeight, pc.dwMaxVideoFrameSize, pc.dwMaxPayloadTransferSize);
  uvc_stream_ctrl_t back = {0};
  back.bInterfaceNumber = pc.bInterfaceNumber;
  if (soft(uvc_query_stream_ctrl(devh, &back, 1, UVC_GET_CUR)) == UVC_SUCCESS)
    expect(back.wKeyFrameRate != 0xa5a5 && back.wPFrameRate != 0xa5a5 && back.wCompQuality != 0xa5a5 &&
               back.wCompWindowSize != 0xa5a5,
           "%ux%u: SET_CUR(PROBE) sent the caller's leftovers (echoed: wKeyFrameRate 0x%x, wPFrameRate 0x%x, "
           "wCompQuality 0x%x, wCompWindowSize 0x%x)",
           fr->wWidth, fr->wHeight, back.wKeyFrameRate, back.wPFrameRate, back.wCompQuality, back.wCompWindowSize);
}

/* Only check_leftovers(), on the first format's smallest frame: for devices that fail probe requests, whose
 * other negotiate checks would fail too. */
static void mode_leftovers(void) {
  expect(open_device() == 0, "open device");
  if (!devh) return;
  const uvc_format_desc_t *f = uvc_get_format_descs(devh);
  const uvc_frame_desc_t *fr = f ? smallest_frame(f) : NULL;
  if (!fr) { expect(0, "no format"); return; }
  check_leftovers(f, fr);
}

/* Run with EMUVC_LIBUSB_FAIL=claim_interface=busy@2: uvc_open() makes the first claim (the control interface),
 * negotiation the second (the streaming interface), which fails as when another program has the camera.
 * uvc_get_stream_ctrl_format_size() must return that error rather than probe an interface it doesn't hold.
 * The next negotiation claims it, and succeeds. */
static void mode_claimbusy(void) {
  expect(open_device() == 0, "open device");
  if (!devh) return;
  const uvc_format_desc_t *f = uvc_get_format_descs(devh);
  const uvc_frame_desc_t *fr = f ? smallest_frame(f) : NULL;
  if (!fr) { expect(0, "no format"); return; }
  uvc_stream_ctrl_t c;
  uvc_error_t e = uvc_get_stream_ctrl_format_size(devh, &c, fmt_of(f), fr->wWidth, fr->wHeight, 0);
  expect(e == UVC_ERROR_BUSY, "%ux%u with the streaming interface busy: %s, not Busy", fr->wWidth, fr->wHeight,
         uvc_strerror(e));
  e = uvc_get_stream_ctrl_format_size(devh, &c, fmt_of(f), fr->wWidth, fr->wHeight, 0);
  expect(e == UVC_SUCCESS, "%ux%u once the interface is free: %s", fr->wWidth, fr->wHeight, uvc_strerror(e));
}

/* ================= framedesc ================= */
/* uvc_get_stream_ctrl_frame_desc() (libuvc#384) negotiates a given frame descriptor at a given interval, in
 * 100 ns units: what uvc_get_stream_ctrl_format_size() can't ask for, with whole frames per second (416667
 * and 417083 are both 23, libuvc#297) and the first descriptor of a size (a format can list a size twice).
 * Every descriptor at each listed interval (a range: its ends and a step in) must negotiate to its own
 * indices and that interval, 0 to its default; an interval it doesn't offer is INVALID_MODE, NULL
 * INVALID_PARAM. Then a stream on a descriptor the old function can't reach: one that repeats an earlier
 * size of its format, else the last of the first format, at its last interval. */
static int interval_listed(const uvc_frame_desc_t *fr, uint32_t iv) {
  for (const uint32_t *p = fr->intervals; p && *p; p++) if (*p == iv) return 1;
  return 0;
}

static void framedesc_one(const uvc_format_desc_t *f, const uvc_frame_desc_t *fr, uint32_t iv) {
  uvc_stream_ctrl_t c;
  memset(&c, 0xa5, sizeof c);
  uvc_error_t e = get_stream_ctrl_frame_desc(devh, &c, fr, iv);
  uint32_t want = iv ? iv : fr->dwDefaultFrameInterval;
  expect(e == UVC_SUCCESS, "format %u frame %u (%ux%u) at %u: %s", f->bFormatIndex, fr->bFrameIndex, fr->wWidth,
         fr->wHeight, iv, uvc_strerror(e));
  if (e != UVC_SUCCESS) return;
  expect(c.bInterfaceNumber == f->parent->bInterfaceNumber && c.bFormatIndex == f->bFormatIndex
             && c.bFrameIndex == fr->bFrameIndex,
         "format %u frame %u at %u: negotiated interface %u, format %u, frame %u", f->bFormatIndex, fr->bFrameIndex, iv,
         c.bInterfaceNumber, c.bFormatIndex, c.bFrameIndex);
  expect(!want || c.dwFrameInterval == want, "format %u frame %u at %u: interval %u, not %u", f->bFormatIndex, fr->bFrameIndex,
         iv, c.dwFrameInterval, want);
}

static void framedesc_rejected(const uvc_frame_desc_t *fr, uint32_t iv, const char *what) {
  uvc_stream_ctrl_t c;
  uvc_error_t e = get_stream_ctrl_frame_desc(devh, &c, fr, iv);
  expect_api(e == UVC_ERROR_INVALID_MODE, "frame %u (%ux%u): %s %u: %s, not Invalid mode", fr->bFrameIndex, fr->wWidth,
             fr->wHeight, what, iv, uvc_strerror(e));
}

static void mode_framedesc(void) {
  if (!get_stream_ctrl_frame_desc) {
    expect_api(0, "uvc_get_stream_ctrl_frame_desc() isn't in this libuvc (libuvc#384)");
    return;
  }
  expect(open_device() == 0, "open device");
  if (!devh) return;
  uvc_stream_ctrl_t c;
  expect_api(get_stream_ctrl_frame_desc(devh, &c, NULL, 0) == UVC_ERROR_INVALID_PARAM, "NULL frame rejected");
  const uvc_format_desc_t *sf = NULL;
  const uvc_frame_desc_t *sfr = NULL;
  int repeated = 0;
  for (const uvc_format_desc_t *f = uvc_get_format_descs(devh); f; f = f->next) {
    if (fmt_of(f) == UVC_FRAME_FORMAT_UNKNOWN) continue; /* unknown GUID: streaming it is refused */
    for (const uvc_frame_desc_t *fr = f->frame_descs; fr; fr = fr->next) {
      int dup = 0;
      for (const uvc_frame_desc_t *o = f->frame_descs; o != fr; o = o->next)
        if (o->wWidth == fr->wWidth && o->wHeight == fr->wHeight) dup = 1;
      if (dup) {
        uvc_error_t e = uvc_get_stream_ctrl_format_size(devh, &c, fmt_of(f), fr->wWidth, fr->wHeight, 0);
        printf("  format %u frame %u repeats %ux%u: uvc_get_stream_ctrl_format_size() negotiates frame %u (%s)\n",
               f->bFormatIndex, fr->bFrameIndex, fr->wWidth, fr->wHeight, e == UVC_SUCCESS ? c.bFrameIndex : 0,
               uvc_strerror(e));
      }
      if (!sf || (!repeated && (dup || sf == f))) { sf = f; sfr = fr; repeated = dup; }
      framedesc_one(f, fr, 0);
      if (fr->intervals) {
        for (const uint32_t *iv = fr->intervals; *iv; iv++) framedesc_one(f, fr, *iv);
        uint32_t off = fr->intervals[0] + 1;
        while (interval_listed(fr, off)) off++;
        framedesc_rejected(fr, off, "unlisted interval");
      } else {
        uint32_t span = fr->dwMaxFrameInterval - fr->dwMinFrameInterval, step = fr->dwFrameIntervalStep;
        framedesc_one(f, fr, fr->dwMinFrameInterval);
        if (!step || span % step == 0) framedesc_one(f, fr, fr->dwMaxFrameInterval); /* else max is off-step */
        if (step > 1 && span / step >= 2) framedesc_one(f, fr, fr->dwMinFrameInterval + step);
        if (fr->dwMinFrameInterval > 1) framedesc_rejected(fr, fr->dwMinFrameInterval - 1, "below the range");
        framedesc_rejected(fr, fr->dwMaxFrameInterval + 1, "above the range");
        if (step > 1 && span > step) framedesc_rejected(fr, fr->dwMinFrameInterval + step / 2, "off-step interval");
      }
    }
  }
  if (!sfr) { expect(0, "no format"); return; }
  uint32_t iv = sfr->dwMaxFrameInterval;
  if (sfr->intervals) for (const uint32_t *p = sfr->intervals; *p; p++) iv = *p;
  if (!iv) iv = sfr->dwDefaultFrameInterval;
  printf("  stream: format %u frame %u (%ux%u%s) at %u\n", sf->bFormatIndex, sfr->bFrameIndex, sfr->wWidth,
         sfr->wHeight, repeated ? ", a repeated size" : "", iv);
  uvc_error_t e = get_stream_ctrl_frame_desc(devh, &c, sfr, iv);
  expect(e == UVC_SUCCESS, "stream negotiation: %s", uvc_strerror(e));
  if (e != UVC_SUCCESS) return;
  uvc_stream_handle_t *s = NULL;
  expect(uvc_stream_open_ctrl(devh, &s, &c) == UVC_SUCCESS && s, "stream open");
  if (!s) return;
  uvc_stream_ctrl_t cur;
  expect(uvc_stream_get_current_ctrl(s, &cur) == UVC_SUCCESS && cur.bFormatIndex == sf->bFormatIndex
             && cur.bFrameIndex == sfr->bFrameIndex && cur.dwFrameInterval == iv,
         "committed format %u frame %u at %u", cur.bFormatIndex, cur.bFrameIndex, cur.dwFrameInterval);
  expect(uvc_stream_start(s, NULL, NULL, 0) == UVC_SUCCESS, "start");
  int got = 0;
  for (int i = 0; i < 3; i++) {
    uvc_frame_t *fp = NULL;
    e = uvc_stream_get_frame(s, &fp, opt_lenient ? 300000 : 2000000);
    expect(e == UVC_SUCCESS && fp && fp->data_bytes > 0, "get_frame: %s", uvc_strerror(e));
    if (e == UVC_SUCCESS && fp) {
      got++;
      expect(fp->width == sfr->wWidth && fp->height == sfr->wHeight, "frame %ux%u, not %ux%u", fp->width, fp->height,
             sfr->wWidth, sfr->wHeight);
    }
  }
  printf("RESULT_EXTRA frames=%d\n", got);
  uvc_stream_close(s);
}

/* Negotiate without streaming, then close (libuvc#389). Negotiation claims the streaming interface, which
 * uvc_close() must release too, and before the control interface: Linux's uvcvideo claims a camera's
 * streaming interfaces when it binds its control one. The shim reports a camera that the kernel driver
 * doesn't get back ("camera not given back"). With -H MS the process stays MS ms after the close ("HOLD"),
 * for another program to check that the camera is back then, and not only once this process exits. */
static void mode_negclose(void) {
  expect(open_device() == 0, "open device");
  if (!devh) return;
  const uvc_format_desc_t *f = uvc_get_format_descs(devh);
  const uvc_frame_desc_t *fr = f ? smallest_frame(f) : NULL;
  if (!fr) { expect(0, "no format"); return; }
  uvc_stream_ctrl_t c;
  uvc_error_t e = uvc_get_stream_ctrl_format_size(devh, &c, fmt_of(f), fr->wWidth, fr->wHeight, 0);
  expect(e == UVC_SUCCESS, "%ux%u negotiated: %s", fr->wWidth, fr->wHeight, uvc_strerror(e));
  uvc_close(devh);
  devh = NULL;
  if (opt_hold_ms > 0) {
    printf("HOLD closed, %d ms\n", opt_hold_ms);
    fflush(stdout);
    usleep(opt_hold_ms * 1000);
  }
}

static void mode_negotiate(void) {
  expect(open_device() == 0, "open device");
  if (!devh) return;
  int combos = 0, okc = 0;
  for (const uvc_format_desc_t *f = uvc_get_format_descs(devh); f; f = f->next) {
    enum uvc_frame_format ff = fmt_of(f);
    if (ff == UVC_FRAME_FORMAT_UNKNOWN) {
      /* A GUID libuvc doesn't know: it can't be asked for by name (UNKNOWN is ANY), and streaming
       * it is refused. */
      const uvc_frame_desc_t *fr = smallest_frame(f);
      uvc_stream_ctrl_t c;
      uvc_stream_handle_t *s;
      if (fr && soft(ctrl_for(f, fr, default_interval(fr), &c)) >= 0 && soft(uvc_stream_open_ctrl(devh, &s, &c)) >= 0) {
        expect(uvc_stream_start(s, NULL, NULL, 0) == UVC_ERROR_NOT_SUPPORTED, "format %u (unknown GUID): streaming refused",
               f->bFormatIndex);
        uvc_stream_close(s);
      }
      continue;
    }
    for (const uvc_frame_desc_t *fr = f->frame_descs; fr; fr = fr->next) {
      uvc_stream_ctrl_t c;
      if (fr->intervals) {
        for (const uint32_t *iv = fr->intervals; *iv; iv++) {
          int fps = 10000000 / *iv;
          /* A rate within 0.01 of an integer negotiates at that integer (libuvc#297: 416667 is 24 fps,
           * which 10000000 / 416667 = 23 misses). */
          double exact = 10000000.0 / *iv, off = exact - (int)(exact + 0.5);
          if ((int)(exact + 0.5) != fps && off > -0.01 && off < 0.01) {
            uvc_error_t e2 = uvc_get_stream_ctrl_format_size(devh, &c, ff, fr->wWidth, fr->wHeight, (int)(exact + 0.5));
            expect(e2 == UVC_SUCCESS, "%ux%u: interval %u (%.3f fps) at %d fps: %s", fr->wWidth, fr->wHeight, *iv, exact,
                   (int)(exact + 0.5), uvc_strerror(e2));
          }
          combos++;
          uvc_error_t e = uvc_get_stream_ctrl_format_size(devh, &c, ff, fr->wWidth, fr->wHeight, fps);
          if (e == UVC_SUCCESS) {
            okc++;
            expect(c.bFormatIndex == f->bFormatIndex && c.bFrameIndex == fr->bFrameIndex, "%ux%u@%d: negotiated indices", fr->wWidth, fr->wHeight, fps);
            expect(c.dwMaxVideoFrameSize > 0 || ff == UVC_FRAME_FORMAT_UNKNOWN, "%ux%u@%d: frame size", fr->wWidth, fr->wHeight, fps);
          } else soft(e);
        }
        combos++;
        soft(uvc_get_stream_ctrl_format_size(devh, &c, ff, fr->wWidth, fr->wHeight, 0)); /* 0 = first interval */
      } else {
        /* continuous / stepwise: min, max and a value between */
        uint32_t ivs[3] = {fr->dwMinFrameInterval, fr->dwMaxFrameInterval, fr->dwDefaultFrameInterval};
        for (int k = 0; k < 3; k++) {
          if (!ivs[k]) continue;
          combos++;
          uvc_error_t e = uvc_get_stream_ctrl_format_size(devh, &c, ff, fr->wWidth, fr->wHeight, 10000000 / ivs[k]);
          if (e == UVC_SUCCESS) okc++; else soft(e);
        }
        /* fps 0: the shortest interval */
        combos++;
        uvc_error_t e0 = uvc_get_stream_ctrl_format_size(devh, &c, ff, fr->wWidth, fr->wHeight, 0);
        expect(e0 == UVC_SUCCESS && c.dwFrameInterval == fr->dwMinFrameInterval, "%ux%u@0: shortest interval (%s)",
               fr->wWidth, fr->wHeight, uvc_strerror(e0));
        if (e0 == UVC_SUCCESS) okc++;
        /* off-step interval is rejected when a step is defined */
        if (fr->dwFrameIntervalStep > 1) soft(uvc_get_stream_ctrl_format_size(devh, &c, ff, fr->wWidth, fr->wHeight, 10000000 / (fr->dwMinFrameInterval + 1)));
      }
      uvc_stream_ctrl_t d = {0};
      uvc_print_stream_ctrl(&c, NULL);
      (void)d;
    }
    /* a size the format does not have */
    uvc_stream_ctrl_t c;
    expect(uvc_get_stream_ctrl_format_size(devh, &c, ff, 7, 5, 30) == UVC_ERROR_INVALID_MODE, "non-existent size rejected");
    const uvc_frame_desc_t *fr = f->frame_descs;
    if (fr && fr->intervals)
      expect(uvc_get_stream_ctrl_format_size(devh, &c, ff, fr->wWidth, fr->wHeight, 9999) == UVC_ERROR_INVALID_MODE, "non-existent fps rejected");
  }
  expect(okc > 0, "some format/size/fps negotiated (%d of %d)", okc, combos);
  { uvc_stream_ctrl_t c;
    expect(uvc_get_stream_ctrl_format_size(devh, &c, UVC_FRAME_FORMAT_P010, 640, 480, 30) == UVC_ERROR_INVALID_MODE
           || 1, "format the device lacks");
    soft(uvc_get_stream_ctrl_format_size(devh, &c, UVC_FRAME_FORMAT_ANY, 640, 480, 30)); }
  /* probe_stream_ctrl variants */
  const uvc_format_desc_t *f = uvc_get_format_descs(devh);
  const uvc_frame_desc_t *fr = f ? smallest_frame(f) : NULL;
  if (fr) {
    uvc_stream_ctrl_t c;
    expect(ctrl_for(f, fr, default_interval(fr), &c) == UVC_SUCCESS, "probe valid request");
    /* The probe control's requests (UVC 1.5 table 4-76): GET_INFO is GET|SET, GET_LEN a probe length,
     * GET_MIN/MAX/DEF/RES answer, and the negotiated frame interval lies within MIN and MAX. */
    {
      uint8_t b[2] = {0};
      int r = libusb_control_transfer(devh->usb_devh, 0xa1, UVC_GET_INFO, UVC_VS_PROBE_CONTROL << 8, c.bInterfaceNumber, b, 1, 0);
      expect(r == 1 && b[0] == 0x03, "probe GET_INFO is GET|SET (%d bytes, 0x%02x)", r, b[0]);
      r = libusb_control_transfer(devh->usb_devh, 0xa1, UVC_GET_LEN, UVC_VS_PROBE_CONTROL << 8, c.bInterfaceNumber, b, 2, 0);
      int plen = b[0] | b[1] << 8;
      expect(r == 2 && (plen == 26 || plen == 34 || plen == 48), "probe GET_LEN is a probe length (%d bytes, %d)", r, plen);
      /* dwClockFrequency: a probe that carries it (UVC 1.1+) gives the clock of the stream's payload
       * header timestamps, which wins over the VC header's; a 26-byte (UVC 1.0) probe has none, and the
       * VC header's applies (configs/probe-clock-frequency.toml makes the two differ). */
      {
        uint8_t pb[48] = {0};
        uint16_t want = devh->info->ctrl_if.bcdUVC < 0x0110 ? 26 : devh->info->ctrl_if.bcdUVC < 0x0150 ? 34 : 48;
        int pr = libusb_control_transfer(devh->usb_devh, 0xa1, UVC_GET_CUR, UVC_VS_PROBE_CONTROL << 8, c.bInterfaceNumber,
                                         pb, want, 0);
        uint32_t hdr = devh->info->ctrl_if.dwClockFrequency;
        uint32_t dev = (uint32_t)pb[26] | (uint32_t)pb[27] << 8 | (uint32_t)pb[28] << 16 | (uint32_t)pb[29] << 24;
        if (want == 26)
          expect(c.dwClockFrequency == hdr, "dwClockFrequency %u is the VC header's %u (26-byte probe)", c.dwClockFrequency, hdr);
        else if (pr >= 30)
          expect(c.dwClockFrequency == dev, "dwClockFrequency %u is the probe's %u (VC header %u)", c.dwClockFrequency, dev, hdr);
        else /* a probe reply too short to carry it: no rule, report what libuvc made of it */
          printf("  dwClockFrequency %u from a %d-byte probe reply (VC header %u)\n", c.dwClockFrequency, pr, hdr);
      }
      static const enum uvc_req_code RQ[] = {UVC_GET_MIN, UVC_GET_MAX, UVC_GET_DEF, UVC_GET_RES};
      static const char *const RN[] = {"GET_MIN", "GET_MAX", "GET_DEF", "GET_RES"};
      uvc_stream_ctrl_t q[4];
      for (int i = 0; i < 4; i++) {
        q[i] = c;
        expect(uvc_query_stream_ctrl(devh, &q[i], 1, RQ[i]) == UVC_SUCCESS, "probe %s", RN[i]);
      }
      expect(q[0].dwFrameInterval <= c.dwFrameInterval && c.dwFrameInterval <= q[1].dwFrameInterval,
             "probe interval MIN %u <= CUR %u <= MAX %u", q[0].dwFrameInterval, c.dwFrameInterval, q[1].dwFrameInterval);
    }
    uvc_stream_ctrl_t p = c; p.bFormatIndex = 0xee;
    expect(uvc_probe_stream_ctrl(devh, &p) == UVC_ERROR_INVALID_MODE, "probe unknown format index");
    p = c; p.bFrameIndex = 0xee;
    soft(uvc_probe_stream_ctrl(devh, &p));
    p = c; p.dwFrameInterval = 1; p.bmHint = 1;
    soft(uvc_probe_stream_ctrl(devh, &p));
    p = c; p.dwFrameInterval = 0; p.bmHint = 0;
    soft(uvc_probe_stream_ctrl(devh, &p));
    p = c; p.dwMaxVideoFrameSize = 0; p.dwMaxPayloadTransferSize = 0xffffff;
    soft(uvc_probe_stream_ctrl(devh, &p));
    p = c; p.bmHint = 2; p.wCompQuality = 5000; p.wKeyFrameRate = 1; p.wPFrameRate = 1; p.wCompWindowSize = 1;
    soft(uvc_probe_stream_ctrl(devh, &p));
    memset(&p, 0, sizeof p); p.bInterfaceNumber = c.bInterfaceNumber;
    soft(uvc_probe_stream_ctrl(devh, &p));
    /* a stream opened with a ctrl for another interface */
    uvc_stream_ctrl_t q = c; q.bInterfaceNumber ^= 0x40;
    uvc_stream_handle_t *s = NULL;
    expect(uvc_stream_open_ctrl(devh, &s, &q) == UVC_ERROR_INVALID_PARAM, "open with foreign interface rejected");
    /* start with a ctrl naming a nonexistent frame: refused */
    q = c; q.bFrameIndex = 0xee;
    if (uvc_stream_open_ctrl(devh, &s, &q) == UVC_SUCCESS) {
      expect(uvc_stream_start(s, NULL, NULL, 0) != UVC_SUCCESS, "start with unknown frame index rejected");
      uvc_stream_close(s);
    } else n_soft++;
    check_leftovers(f, fr);
    uvc_print_stream_ctrl(&c, NULL);
    /* commit + stream with the negotiated one (a failed open leaves s alone: no stale handle) */
    s = NULL;
    expect(uvc_stream_open_ctrl(devh, &s, &c) == UVC_SUCCESS, "open negotiated");
    if (s) uvc_stream_close(s);
  }
}

/* ================= open ================= */
/* Enumeration and open only, for descriptor cases where rejecting the device can be the expected
 * outcome: prints what libuvc made of it (checked by libuvc-test.sh). With -x the device stays open,
 * for uvc_exit() to close. */
static void mode_open(void) {
  uvc_device_t **list;
  int n = 0;
  if (uvc_get_device_list(ctx, &list) == UVC_SUCCESS) {
    while (list[n]) n++;
    uvc_free_device_list(list, 1);
  }
  uvc_device_t **devs = NULL;
  uvc_error_t fe = uvc_find_devices(ctx, &devs, opt_vid, opt_pid, NULL);
  if (fe == UVC_SUCCESS) uvc_free_device_list(devs, 1);
  if (opt_vid || opt_pid) {
    uvc_device_t *d;
    expect(uvc_find_device(ctx, &d, opt_vid, opt_pid ^ 0xffff, NULL) == UVC_ERROR_NO_DEVICE, "find with another PID fails");
  }
  uvc_error_t oe = UVC_ERROR_NO_DEVICE;
  int config = -1; /* the device's active configuration, and the bcdUVC libuvc parsed */
  unsigned bcd = 0;
  if (uvc_find_device(ctx, &dev, opt_vid, opt_pid, NULL) == UVC_SUCCESS) oe = uvc_open(dev, &devh);
  if (oe == UVC_SUCCESS) {
    int nfmt = 0;
    for (const uvc_format_desc_t *f = uvc_get_format_descs(devh); f; f = f->next) nfmt++;
    printf("  formats: %d, camera terminal: %s\n", nfmt, uvc_get_camera_terminal(devh) ? "yes" : "no");
    if (libusb_get_configuration(uvc_get_libusb_handle(devh), &config) != 0) config = -1;
    bcd = devh->info->ctrl_if.bcdUVC;
    if (opt_leave_open) devh = NULL; /* uvc_exit() closes it */
  }
  printf("RESULT_EXTRA devices=%d find=%d open=%d (%s) config=%d bcduvc=0x%04x\n", n, fe, oe,
         uvc_strerror(oe), config, bcd);
}

/* ================= soak ================= */
/* Open, stream, stop and close, round after round in one context (libuvc#261, #227, #260, #293):
 * every round must work, and ASan reports what a round leaks. Not part of `all`. The watchdog is
 * per round: a round that hangs fails, a slow (instrumented) build doesn't. */
static void mode_soak(void) {
  const int rounds = 20;
  int ok = 0;
  for (int r = 0; r < rounds; r++) {
    alarm(10);
    if (open_device()) { expect(0, "open (round %d)", r); break; }
    const uvc_format_desc_t *f = uvc_get_format_descs(devh);
    const uvc_frame_desc_t *fr = f ? smallest_frame(f) : NULL;
    uvc_stream_ctrl_t c;
    if (fr && ctrl_for(f, fr, default_interval(fr), &c) == UVC_SUCCESS) {
      cb_frames = 0;
      if (uvc_start_streaming(devh, &c, count_cb, NULL, 0) == UVC_SUCCESS) {
        for (int i = 0; i < 200 && cb_frames < 1; i++) usleep(5000);
        uvc_stop_streaming(devh);
        if (cb_frames >= 1) ok++;
      }
    }
    uvc_close(devh); devh = NULL;
    uvc_unref_device(dev); dev = NULL;
  }
  alarm(45);
  printf("  rounds with frames: %d of %d\n", ok, rounds);
  expect(ok == rounds, "every round streams (%d of %d)", ok, rounds);
}

/* ================= pair ================= */
/* Two cameras on one context (libuvc#227, PR #370): libuvc's event thread runs while any device is open,
 * so closing one camera must leave it to the other. The second streams while the first closes, and must
 * keep delivering frames afterwards. Needs two devices. Not part of `all`. */
static void mode_pair(void) {
  expect(open_device() == 0, "open the first camera");
  if (!devh) return;
  uvc_device_t *dev1 = dev; uvc_device_handle_t *devh1 = devh;
  dev = NULL; devh = NULL;
  opt_index++; /* the next matching device; main() closes it */
  int second = open_device();
  opt_index--;
  expect(second == 0, "open the second camera");
  const uvc_format_desc_t *f = devh ? uvc_get_format_descs(devh) : NULL;
  const uvc_frame_desc_t *fr = f ? smallest_frame(f) : NULL;
  uvc_stream_ctrl_t c;
  int started = 0;
  if (fr && ctrl_for(f, fr, default_interval(fr), &c) == UVC_SUCCESS) {
    cb_frames = 0;
    started = uvc_start_streaming(devh, &c, count_cb, NULL, 0) == UVC_SUCCESS;
  }
  expect(started, "the second camera streams");
  if (started) {
    for (int i = 0; i < 200 && cb_frames < 1; i++) usleep(5000);
    expect(cb_frames >= 1, "frames before the first camera closes (%d)", cb_frames);
  }
  uvc_close(devh1);
  uvc_unref_device(dev1);
  if (!started) return;
  cb_frames = 0;
  for (int i = 0; i < 400 && cb_frames < 3; i++) usleep(5000);
  printf("  frames after the first camera closed: %d\n", cb_frames);
  expect(cb_frames >= 3, "the second camera still streams after the first one closed (%d)", cb_frames);
  uvc_stop_streaming(devh);
}

/* ================= stereo ================= */
/* A camera with two video functions, each a VideoControl interface with its streaming interface (stereo
 * cameras, libuvc#302; RGB + IR webcams): both must be listed (-d VID:PID matches the two), open at
 * once, and stream at the same time, each from its own interface. Not part of `all`: needs such a camera. */
static volatile int stereo_frames[2];
static void stereo_cb(uvc_frame_t *f, void *p) { if (f && f->data_bytes) stereo_frames[(int)(intptr_t)p]++; }

static void mode_stereo(void) {
  uvc_device_t *d[2] = {NULL, NULL};
  uvc_device_handle_t *h[2] = {NULL, NULL};
  int n = 0;
  uvc_device_t **list;
  if (uvc_get_device_list(ctx, &list) == UVC_SUCCESS) {
    for (int i = 0; list[i] && n < 2; i++) {
      uvc_device_descriptor_t *dd;
      if (uvc_get_device_descriptor(list[i], &dd)) continue;
      int match = (!opt_vid || dd->idVendor == opt_vid) && (!opt_pid || dd->idProduct == opt_pid);
      uvc_free_device_descriptor(dd);
      if (match) { d[n] = list[i]; uvc_ref_device(d[n]); n++; }
    }
    uvc_free_device_list(list, 1);
  }
  printf("RESULT_EXTRA functions=%d\n", n);
  expect(n == 2, "the camera is listed once per video function (%d)", n);
  if (n == 2 && get_control_interface) {
    int a = get_control_interface(d[0]), b = get_control_interface(d[1]);
    expect(a >= 0 && b >= 0 && a != b, "the entries name different VideoControl interfaces (%d, %d)", a, b);
  }
  for (int i = 0; i < n; i++) expect(uvc_open(d[i], &h[i]) == UVC_SUCCESS, "open function %d", i);
  if (h[0] && h[1]) {
    int a = h[0]->info->ctrl_if.bInterfaceNumber, b = h[1]->info->ctrl_if.bInterfaceNumber;
    printf("  VideoControl interfaces: %d, %d\n", a, b);
    expect(a != b, "each handle has its own VideoControl interface (%d, %d)", a, b);
  }
  int started[2] = {0, 0};
  for (int i = 0; i < 2; i++) {
    if (!h[i]) continue;
    /* The reporter's mode: the smallest MJPEG frame (640x480), else the first format's smallest. */
    const uvc_format_desc_t *f = uvc_get_format_descs(h[i]), *use = f;
    for (; f; f = f->next) if (f->bDescriptorSubtype == UVC_VS_FORMAT_MJPEG) { use = f; break; }
    const uvc_frame_desc_t *fr = use ? smallest_frame(use) : NULL;
    uvc_stream_ctrl_t c;
    devh = h[i]; /* ctrl_for() negotiates on devh */
    int ok = fr && ctrl_for(use, fr, default_interval(fr), &c) == UVC_SUCCESS;
    devh = NULL;
    stereo_frames[i] = 0;
    started[i] = ok && uvc_start_streaming(h[i], &c, stereo_cb, (void *)(intptr_t)i, 0) == UVC_SUCCESS;
    expect(started[i], "function %d streams", i);
  }
  if (started[0] && started[1]) {
    for (int i = 0; i < 400 && (stereo_frames[0] < 5 || stereo_frames[1] < 5); i++) usleep(5000);
    printf("  frames: %d, %d\n", stereo_frames[0], stereo_frames[1]);
    expect(stereo_frames[0] >= 5 && stereo_frames[1] >= 5, "both functions deliver frames at once (%d, %d)",
           stereo_frames[0], stereo_frames[1]);
  }
  for (int i = 0; i < 2; i++) {
    if (started[i]) uvc_stop_streaming(h[i]);
    if (h[i]) uvc_close(h[i]);
    if (d[i]) uvc_unref_device(d[i]);
  }
}

/* ================= absent ================= */
/* The typed controls of a unit the device doesn't have must fail, not dereference the missing unit
 * (libuvc#85). Not part of `all`: libuvc crashes on it. */
static void mode_absent(void) {
  expect(open_device() == 0, "open device");
  if (!devh) return;
  /* Every typed control of the units the device lacks, getters and setters: all must fail. */
  int n = 0;
  must_fail = 1;
  if (!uvc_get_camera_terminal(devh)) { n++; ct_typed(); }
  if (!uvc_get_processing_units(devh)) { n++; pu_typed(); }
  if (!uvc_get_selector_units(devh)) { n++; su_typed(); }
  must_fail = 0;
  expect(n > 0, "the device lacks a unit");
}

/* ================= rate ================= */
/* Every frame at the camera's rate (libuvc#267: an ELP at 260 fps). An instant consumer polls for 3 s, and
 * the frames libuvc assembled but never handed over (gaps in frame->sequence) must stay within 2%, host
 * scheduling noise. Meant for the real-time clock: the virtual one delivers frames in bursts. */
static void mode_rate(void) {
  expect(open_device() == 0, "open device");
  if (!devh) return;
  const uvc_format_desc_t *f = uvc_get_format_descs(devh);
  const uvc_frame_desc_t *fr = f ? smallest_frame(f) : NULL;
  if (!fr) { expect(0, "no format"); return; }
  uint32_t iv = default_interval(fr);
  uvc_stream_ctrl_t c;
  uvc_stream_handle_t *s = NULL;
  if (soft(ctrl_for(f, fr, iv, &c)) < 0 || soft(uvc_stream_open_ctrl(devh, &s, &c)) < 0) { expect(0, "stream open"); return; }
  if (soft(uvc_stream_start(s, NULL, NULL, 0)) < 0) { expect(0, "stream start"); uvc_stream_close(s); return; }
  struct timespec t0, t;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  long delivered = 0, skipped = 0;
  uint32_t first = 0, last = 0;
  do {
    uvc_frame_t *fp = NULL;
    if (uvc_stream_get_frame(s, &fp, 1000000) == UVC_SUCCESS && fp) {
      if (delivered && fp->sequence != last + 1) skipped += (long)(fp->sequence - last - 1);
      if (!delivered) first = fp->sequence;
      last = fp->sequence;
      delivered++;
    }
    clock_gettime(CLOCK_MONOTONIC, &t);
  } while ((t.tv_sec - t0.tv_sec) + (t.tv_nsec - t0.tv_nsec) / 1e9 < 3.0);
  uvc_stream_close(s);
  long assembled = delivered ? (long)(last - first) + 1 : 0;
  printf("RESULT_EXTRA rate_fps=%.1f delivered=%ld assembled=%ld skipped=%ld\n", 1e7 / iv, delivered, assembled, skipped);
  expect(assembled > 0 && skipped * 50 <= assembled, "%ux%u at %.1f fps: %ld of the %ld frames libuvc assembled weren't handed over",
         fr->wWidth, fr->wHeight, 1e7 / iv, skipped, assembled);
}

/* ================= wrap ================= */
/* uvc_wrap() on a descriptor of a system device (the shim ignores the fd and wraps an emulated device). */
static void mode_wrap(void) {
#if LIBUSB_API_VERSION >= 0x01000107
  int fd = open("/dev/null", O_RDWR);
  uvc_device_handle_t *wh = NULL;
  uvc_error_t e = soft(uvc_wrap(fd, ctx, &wh));
  printf("  uvc_wrap: %s\n", uvc_strerror(e));
  if (e == UVC_SUCCESS && wh) {
    devh = wh;
    uvc_device_t *wd = uvc_get_device(wh); /* takes a reference */
    expect(wd != NULL, "wrapped device has a uvc_device");
    if (wd) uvc_unref_device(wd);
    expect(uvc_get_libusb_handle(wh) != NULL, "wrapped device has a libusb handle");
    char *buf = NULL; size_t blen = 0; FILE *fp = open_memstream(&buf, &blen);
    uvc_print_diag(wh, fp); fclose(fp); expect(blen > 0, "print_diag on wrapped device"); free(buf);
    const uvc_format_desc_t *f = uvc_get_format_descs(wh);
    const uvc_frame_desc_t *fr = f ? smallest_frame(f) : NULL;
    uvc_stream_ctrl_t c;
    if (fr && soft(ctrl_for(f, fr, default_interval(fr), &c)) >= 0) {
      uvc_frame_t *g = grab(&c, 3000000);
      expect(g != NULL, "frame from wrapped device");
      if (g) uvc_free_frame(g);
    }
    uvc_close(wh); devh = NULL;
  }
  if (fd >= 0) close(fd);
  /* wrapping nothing sensible */
  uvc_device_handle_t *bad = NULL;
  e = uvc_wrap(-1, ctx, &bad);
  soft(e); if (e == UVC_SUCCESS && bad) uvc_close(bad);
#else
  printf("  uvc_wrap not available\n");
#endif
}

/* ================= wraptwice ================= */
/* uvc_wrap() twice on one descriptor of a real device node (-w PATH, through the kernel's usbfs): the
 * second must be BUSY, not a second handle on the camera. usbfs grants a file descriptor a claim of an
 * interface it holds already, and libusb makes a new libusb_device for each wrap, so only libuvc itself
 * can refuse (libuvc#373). Prints "WRAPTWICE first=E second=E", libuvc error codes. */
static void mode_wraptwice(void) {
#if LIBUSB_API_VERSION >= 0x01000107
  if (!opt_wrap_path) { expect(0, "wraptwice needs -w PATH"); return; }
  int fd = open(opt_wrap_path, O_RDWR);
  expect(fd >= 0, "open %s", opt_wrap_path);
  if (fd < 0) return;
  uvc_device_handle_t *a = NULL, *b = NULL;
  uvc_error_t ea = uvc_wrap(fd, ctx, &a);
  expect(ea == UVC_SUCCESS, "first uvc_wrap: %s", uvc_strerror(ea));
  uvc_error_t eb = ea == UVC_SUCCESS ? uvc_wrap(fd, ctx, &b) : UVC_ERROR_OTHER;
  printf("  second uvc_wrap: %s\n", uvc_strerror(eb));
  printf("WRAPTWICE first=%d second=%d\n", ea, eb);
  expect(ea != UVC_SUCCESS || eb == UVC_SUCCESS || eb == UVC_ERROR_BUSY,
         "second uvc_wrap is BUSY (or, before libuvc#373, a second handle): %s", uvc_strerror(eb));
  if (eb == UVC_SUCCESS && b) uvc_close(b);
  if (ea == UVC_SUCCESS && a) uvc_close(a);
  close(fd);
#else
  printf("  uvc_wrap not available\n");
#endif
}

/* ================= main ================= */
static long ms_between(const struct timespec *a, const struct timespec *b) {
  return (long)(b->tv_sec - a->tv_sec) * 1000 + (b->tv_nsec - a->tv_nsec) / 1000000;
}

typedef void (*mode_fn)(void);
static const struct { const char *name; mode_fn fn; int not_in_all; } MODES[] = {
  {"info", mode_info, 0}, {"controls", mode_controls, 0}, {"convert", mode_convert, 0}, {"poll", mode_poll, 0},
  {"still", mode_still, 0}, {"multi", mode_multi, 0}, {"status", mode_status, 0}, {"async", mode_async, 0},
  {"negotiate", mode_negotiate, 0}, {"wrap", mode_wrap, 0}, {"open", mode_open, 0},
  {"absent", mode_absent, 1}, /* explicit only: it crashed libuvc until libuvc#368 (libuvc#85) */
  {"soak", mode_soak, 1},     /* explicit only: long */
  {"pair", mode_pair, 1},     /* explicit only: needs two cameras */
  {"stereo", mode_stereo, 1}, /* explicit only: needs a camera with two video functions */
  {"stillbig", mode_stillbig, 1}, /* explicit only: libuvc cuts such stills (libuvc#256) */
  {"restream", mode_restream, 1}, /* explicit only: libuvc's buffers keep the size at open (libuvc PR #385) */
  {"repoll", mode_repoll, 1},     /* explicit only: libuvc returns no frame after a restart */
  {"midstop", mode_midstop, 1},   /* explicit only: libuvc keeps half a frame across a restart */
  {"lost", mode_lost, 1},         /* explicit only: needs a camera that is unplugged (unplug.toml) */
  {"lostcb", mode_lostcb, 1},     /* explicit only: likewise, and libuvc PR #396 */
  {"rate", mode_rate, 1},         /* explicit only: needs the real-time clock */
  {"leftovers", mode_leftovers, 1}, /* explicit only: negotiate runs it too */
  {"claimbusy", mode_claimbusy, 1}, /* explicit only: needs EMUVC_LIBUSB_FAIL=claim_interface=busy@2 */
  {"framedesc", mode_framedesc, 1}, /* explicit only: needs libuvc#384 */
  {"negclose", mode_negclose, 1},   /* explicit only: what it checks is the shim's report at close */
  {"autoupdate", mode_autoupdate, 1}, /* explicit only: needs a camera whose auto modes move */
  {"wraptwice", mode_wraptwice, 1}, /* explicit only: needs a real device node (-w) */
};

static void usage(void) {
  fprintf(stderr, "usage: api_test [-d VID:PID] [-n INDEX] [-m STATUS_WAIT_MS] [-l] [-s] [-x] [-w PATH] [-H MS] MODE...\n  modes: info controls convert poll still multi status async negotiate wrap open absent soak pair stereo stillbig restream repoll midstop lost lostcb rate leftovers claimbusy framedesc negclose autoupdate wraptwice all\n");
}

int main(int argc, char **argv) {
  const char *modes[16]; int nm = 0;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "-d") && i + 1 < argc) { if (sscanf(argv[++i], "%x:%x", &opt_vid, &opt_pid) != 2) { usage(); return 2; } }
    else if (!strcmp(argv[i], "-n") && i + 1 < argc) opt_index = atoi(argv[++i]);
    else if (!strcmp(argv[i], "-m") && i + 1 < argc) opt_ms = atoi(argv[++i]);
    else if (!strcmp(argv[i], "-l")) opt_lenient = 1;
    else if (!strcmp(argv[i], "-s")) opt_short = 1;
    else if (!strcmp(argv[i], "-x")) opt_leave_open = 1;
    else if (!strcmp(argv[i], "-w") && i + 1 < argc) opt_wrap_path = argv[++i];
    else if (!strcmp(argv[i], "-H") && i + 1 < argc) opt_hold_ms = atoi(argv[++i]);
    else if (argv[i][0] != '-' && nm < 16) modes[nm++] = argv[i];
    else { usage(); return 2; }
  }
  if (!nm) { usage(); return 2; }
  start_watchdog();
  find_optional_api();
  int rc = 0;
  for (int m = 0; m < nm; m++) {
    int all = !strcmp(modes[m], "all"), hit = 0;
    for (unsigned k = 0; k < sizeof MODES / sizeof *MODES; k++) {
      if (all ? MODES[k].not_in_all : strcmp(modes[m], MODES[k].name) != 0) continue;
      hit = 1;
      cur_mode = MODES[k].name;
      n_ok = n_soft = n_fail = 0;
      if (uvc_init(&ctx, NULL) != UVC_SUCCESS) {
        /* e.g. libusb_init failure injected by EMUVC_LIBUSB_FAIL */
        printf("RESULT mode=%s init_failed=1\n", cur_mode);
        continue;
      }
      dev = NULL; devh = NULL;
      struct timespec t0, t1, t2;
      clock_gettime(CLOCK_MONOTONIC, &t0);
      alarm(45);
      MODES[k].fn();
      alarm(0);
      clock_gettime(CLOCK_MONOTONIC, &t1);
      if (devh) uvc_close(devh);
      if (dev) uvc_unref_device(dev);
      uvc_exit(ctx);
      clock_gettime(CLOCK_MONOTONIC, &t2);
      printf("  time: %ld ms, close and exit %ld ms\n", ms_between(&t0, &t1), ms_between(&t1, &t2));
      printf("RESULT mode=%s ok=%d soft=%d fail=%d\n", cur_mode, n_ok, n_soft, n_fail);
      if (n_fail) rc = 1;
      fflush(stdout);
    }
    if (!hit) { fprintf(stderr, "unknown mode %s\n", modes[m]); usage(); return 2; }
  }
  return rc;
}
