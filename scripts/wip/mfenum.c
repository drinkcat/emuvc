/* WIP: list Media Foundation video capture sources; read samples from one.
 * usage: mfenum                       list devices and their native types
 *        mfenum NAME [FOURCC WxH]     read 10 samples from the device named NAME (or whose
 *                                     lowercase symbolic link contains NAME), in that native type
 *                                     (default: the current type) */
#define COBJMACROS
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static ULONGLONG t0;
#define LOG(...) (printf("mfenum %6llu ms: ", GetTickCount64() - t0), printf(__VA_ARGS__), fflush(stdout))

static DWORD WINAPI watchdog(void *arg) {
  (void)arg;
  for (int i = 1;; i++) {
    Sleep(5000);
    LOG("... still waiting (%d s)\n", i * 5);
    if (i == 4) { LOG("giving up\n"); ExitProcess(3); }
  }
}

static void describe(IMFMediaType *mt, char *out, size_t n) {
  GUID sub = {0};
  UINT64 size = 0, rate = 0;
  IMFMediaType_GetGUID(mt, &MF_MT_SUBTYPE, &sub);
  IMFMediaType_GetUINT64(mt, &MF_MT_FRAME_SIZE, &size);
  IMFMediaType_GetUINT64(mt, &MF_MT_FRAME_RATE, &rate);
  snprintf(out, n, "%.4s %ux%u %u/%u", (char *)&sub.Data1, (UINT32)(size >> 32), (UINT32)size,
           (UINT32)(rate >> 32), (UINT32)rate);
}

int main(int argc, char **argv) {
  t0 = GetTickCount64();
  HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
  if (SUCCEEDED(hr)) hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
  if (FAILED(hr)) { LOG("MFStartup 0x%08lx\n", hr); return 2; }
  IMFAttributes *attr = NULL;
  MFCreateAttributes(&attr, 1);
  IMFAttributes_SetGUID(attr, &MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, &MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
  IMFActivate **devs = NULL;
  UINT32 n = 0;
  hr = MFEnumDeviceSources(attr, &devs, &n);
  LOG("MFEnumDeviceSources 0x%08lx, %u device(s)\n", hr, n);
  int only = argc > 1 ? -2 : -1;
  WCHAR want_name[256] = L"";
  if (argc > 1) MultiByteToWideChar(CP_UTF8, 0, argv[1], -1, want_name, 256);
  for (UINT32 i = 0; i < n; i++) {
    WCHAR *name = NULL;
    UINT32 len;
    IMFActivate_GetAllocatedString(devs[i], &MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &name, &len);
    WCHAR *link = NULL;
    IMFActivate_GetAllocatedString(devs[i], &MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &link, &len);
    if (link) CharLowerW(link);
    if (only == -2 && !(name && !wcscmp(name, want_name)) && !(link && wcsstr(link, want_name))) continue;
    LOG("[%u] %ls %ls\n", i, name ? name : L"?", link ? link : L"?");
    IMFMediaSource *src = NULL;
    hr = IMFActivate_ActivateObject(devs[i], &IID_IMFMediaSource, (void **)&src);
    if (FAILED(hr)) { LOG("activate 0x%08lx\n", hr); continue; }
    IMFSourceReader *rd = NULL;
    hr = MFCreateSourceReaderFromMediaSource(src, NULL, &rd);
    if (FAILED(hr)) { LOG("source reader 0x%08lx\n", hr); continue; }
    IMFMediaType *want = NULL;
    for (DWORD t = 0;; t++) {
      IMFMediaType *mt = NULL;
      char d[64];
      if (FAILED(IMFSourceReader_GetNativeMediaType(rd, MF_SOURCE_READER_FIRST_VIDEO_STREAM, t, &mt))) break;
      describe(mt, d, sizeof d);
      if (only == -1) printf("  type %lu: %s\n", t, d);
      if (argc > 3 && !want && !strncmp(d, argv[2], 4) && !strncmp(d + 5, argv[3], strlen(argv[3])) &&
          d[5 + strlen(argv[3])] == ' ')
        want = mt;
      else
        IMFMediaType_Release(mt);
    }
    if (only == -1) { IMFSourceReader_Release(rd); IMFMediaSource_Shutdown(src); continue; }
    if (argc > 3 && !want) { LOG("no native type %s %s\n", argv[2], argv[3]); return 2; }
    if (want) {
      hr = IMFSourceReader_SetCurrentMediaType(rd, MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, want);
      LOG("SetCurrentMediaType 0x%08lx\n", hr);
    }
    IMFMediaType *cur = NULL;
    char d[64] = "?";
    if (SUCCEEDED(IMFSourceReader_GetCurrentMediaType(rd, MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur)))
      describe(cur, d, sizeof d);
    LOG("reading, current type %s\n", d);
    CreateThread(NULL, 0, watchdog, NULL, 0, NULL);
    int got = 0;
    for (int k = 0; k < 40 && got < 10; k++) {
      DWORD stream = 0, flags = 0;
      LONGLONG ts = 0;
      IMFSample *s = NULL;
      hr = IMFSourceReader_ReadSample(rd, MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &stream, &flags, &ts, &s);
      DWORD bytes = 0;
      if (s) IMFSample_GetTotalLength(s, &bytes);
      LOG("ReadSample 0x%08lx flags 0x%lx ts %lld: %s %lu bytes\n", hr, flags, ts, s ? "sample" : "no sample", bytes);
      if (FAILED(hr) || (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_ENDOFSTREAM))) break;
      if (s) { got++; IMFSample_Release(s); }
    }
    LOG("%d samples\n", got);
    IMFSourceReader_Release(rd);
    IMFMediaSource_Shutdown(src);
    return got == 10 ? 0 : 1;
  }
  MFShutdown();
  if (only == -2) { LOG("no device %s\n", argv[1]); return 2; }
  return 0;
}
