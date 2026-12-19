/* Captures frames from a camera with Media Foundation (through the Windows Camera Frame Server),
 * for scripts/windows-usbip-test.sh: the samples go to a file, for `emuvc check-frames`.
 *
 *   mf_capture                                   list the cameras and their native types
 *   mf_capture LINK FORMAT WxH COUNT OUT         COUNT frames of camera LINK (a part of its
 *                                                symbolic link, e.g. vid_30c9&pid_0052&mi_00)
 *                                                in native FORMAT (YUY2, NV12, MJPG, L8)
 *
 * Exit status: 0 with COUNT frames, 1 if it got fewer (20 s at most), 2 on a setup error. */
#define COBJMACROS
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

static DWORD WINAPI watchdog(void *arg) {
  Sleep(20000);
  fprintf(stderr, "mf_capture: %s: no frame for 20 s\n", (const char *)arg);
  ExitProcess(1);
}

/* The subtype's Data1: a FOURCC, or a D3DFORMAT for L8 (8-bit luminance, IR cameras). */
static DWORD subtype_code(const char *s) {
  if (!strcmp(s, "L8")) return 50;
  DWORD c = 0;
  for (int i = 0; i < 4 && s[i]; i++) c |= (DWORD)(unsigned char)s[i] << (8 * i);
  return c;
}

static void describe(IMFMediaType *mt, char *out, size_t n) {
  GUID sub = {0};
  UINT64 size = 0, rate = 0;
  IMFMediaType_GetGUID(mt, &MF_MT_SUBTYPE, &sub);
  IMFMediaType_GetUINT64(mt, &MF_MT_FRAME_SIZE, &size);
  IMFMediaType_GetUINT64(mt, &MF_MT_FRAME_RATE, &rate);
  char fourcc[5] = "L8";
  if (sub.Data1 != 50) memcpy(fourcc, &sub.Data1, 4), fourcc[4] = 0;
  snprintf(out, n, "%s %ux%u %u/%u", fourcc, (UINT32)(size >> 32), (UINT32)size,
           (UINT32)(rate >> 32), (UINT32)rate);
}

int main(int argc, char **argv) {
  if (argc != 1 && argc != 6) {
    fprintf(stderr, "usage: mf_capture [LINK FORMAT WxH COUNT OUT]\n");
    return 2;
  }
  HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
  if (SUCCEEDED(hr)) hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
  IMFAttributes *attr = NULL;
  if (SUCCEEDED(hr)) hr = MFCreateAttributes(&attr, 1);
  if (SUCCEEDED(hr))
    hr = IMFAttributes_SetGUID(attr, &MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                               &MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
  IMFActivate **devs = NULL;
  UINT32 n = 0;
  if (SUCCEEDED(hr)) hr = MFEnumDeviceSources(attr, &devs, &n);
  if (FAILED(hr)) {
    fprintf(stderr, "mf_capture: Media Foundation: 0x%08lx\n", hr);
    return 2;
  }
  WCHAR want[256] = L"";
  if (argc > 1) MultiByteToWideChar(CP_UTF8, 0, argv[1], -1, want, 256), CharLowerW(want);
  for (UINT32 i = 0; i < n; i++) {
    WCHAR *name = NULL, *link = NULL;
    UINT32 len;
    IMFActivate_GetAllocatedString(devs[i], &MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &name, &len);
    IMFActivate_GetAllocatedString(devs[i], &MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK,
                                   &link, &len);
    if (link) CharLowerW(link);
    if (argc > 1 && !(link && wcsstr(link, want))) continue;
    printf("%ls: %ls\n", name ? name : L"?", link ? link : L"?");
    IMFMediaSource *src = NULL;
    IMFSourceReader *rd = NULL;
    hr = IMFActivate_ActivateObject(devs[i], &IID_IMFMediaSource, (void **)&src);
    if (SUCCEEDED(hr)) hr = MFCreateSourceReaderFromMediaSource(src, NULL, &rd);
    if (FAILED(hr)) {
      /* 0x80070005: camera access denied (Settings, Privacy, Camera, desktop apps). */
      fprintf(stderr, "mf_capture: opening the camera: 0x%08lx\n", hr);
      if (argc > 1) return 2;
      continue;
    }
    IMFMediaType *chosen = NULL;
    char d[64];
    for (DWORD t = 0;; t++) {
      IMFMediaType *mt = NULL;
      if (FAILED(IMFSourceReader_GetNativeMediaType(rd, MF_SOURCE_READER_FIRST_VIDEO_STREAM, t, &mt)))
        break;
      describe(mt, d, sizeof d);
      GUID sub = {0};
      UINT64 size = 0;
      IMFMediaType_GetGUID(mt, &MF_MT_SUBTYPE, &sub);
      IMFMediaType_GetUINT64(mt, &MF_MT_FRAME_SIZE, &size);
      char wxh[32];
      snprintf(wxh, sizeof wxh, "%ux%u", (UINT32)(size >> 32), (UINT32)size);
      if (argc == 1)
        printf("  %s\n", d);
      else if (!chosen && sub.Data1 == subtype_code(argv[2]) && !strcmp(wxh, argv[3]))
        chosen = mt, mt = NULL;
      if (mt) IMFMediaType_Release(mt);
    }
    if (argc == 1) {
      IMFSourceReader_Release(rd);
      IMFMediaSource_Shutdown(src);
      continue;
    }
    if (!chosen) {
      fprintf(stderr, "mf_capture: no native type %s %s\n", argv[2], argv[3]);
      return 2;
    }
    hr = IMFSourceReader_SetCurrentMediaType(rd, MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, chosen);
    if (FAILED(hr)) {
      fprintf(stderr, "mf_capture: SetCurrentMediaType: 0x%08lx\n", hr);
      return 2;
    }
    describe(chosen, d, sizeof d);
    FILE *out = fopen(argv[5], "wb");
    if (!out) {
      perror(argv[5]);
      return 2;
    }
    CreateThread(NULL, 0, watchdog, argv[1], 0, NULL);
    int want_frames = atoi(argv[4]), got = 0;
    while (got < want_frames) {
      DWORD stream = 0, flags = 0;
      LONGLONG ts = 0;
      IMFSample *s = NULL;
      hr = IMFSourceReader_ReadSample(rd, MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &stream, &flags,
                                      &ts, &s);
      if (FAILED(hr) || (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_ENDOFSTREAM))) {
        fprintf(stderr, "mf_capture: ReadSample: 0x%08lx, flags 0x%lx\n", hr, flags);
        break;
      }
      if (!s) continue; /* a stream tick */
      IMFMediaBuffer *buf = NULL;
      BYTE *p;
      DWORD bytes;
      if (SUCCEEDED(IMFSample_ConvertToContiguousBuffer(s, &buf)) &&
          SUCCEEDED(IMFMediaBuffer_Lock(buf, &p, NULL, &bytes))) {
        fwrite(p, 1, bytes, out);
        IMFMediaBuffer_Unlock(buf);
        got++;
      }
      if (buf) IMFMediaBuffer_Release(buf);
      IMFSample_Release(s);
    }
    fclose(out);
    printf("mf_capture: %d frames, %s\n", got, d);
    IMFSourceReader_Release(rd);
    IMFMediaSource_Shutdown(src);
    return got == want_frames ? 0 : 1;
  }
  if (argc > 1) {
    fprintf(stderr, "mf_capture: no camera %s\n", argv[1]);
    return 2;
  }
  return 0;
}
