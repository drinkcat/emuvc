/* WIP: list Media Foundation video capture sources, and read a few samples from each. */
#define COBJMACROS
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <stdio.h>

int main(void) {
  HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
  if (SUCCEEDED(hr)) hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
  if (FAILED(hr)) { printf("mfenum: MFStartup 0x%08lx\n", hr); return 2; }
  IMFAttributes *attr = NULL;
  MFCreateAttributes(&attr, 1);
  IMFAttributes_SetGUID(attr, &MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, &MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
  IMFActivate **devs = NULL;
  UINT32 n = 0;
  hr = MFEnumDeviceSources(attr, &devs, &n);
  printf("mfenum: MFEnumDeviceSources 0x%08lx, %u device(s)\n", hr, n);
  for (UINT32 i = 0; i < n; i++) {
    WCHAR *name = NULL, *link = NULL;
    UINT32 len;
    IMFActivate_GetAllocatedString(devs[i], &MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &name, &len);
    IMFActivate_GetAllocatedString(devs[i], &MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &link, &len);
    printf("mfenum: [%u] %ls\n        %ls\n", i, name ? name : L"?", link ? link : L"?");
    IMFMediaSource *src = NULL;
    hr = IMFActivate_ActivateObject(devs[i], &IID_IMFMediaSource, (void **)&src);
    if (FAILED(hr)) { printf("mfenum: activate 0x%08lx\n", hr); continue; }
    IMFSourceReader *rd = NULL;
    hr = MFCreateSourceReaderFromMediaSource(src, NULL, &rd);
    if (FAILED(hr)) { printf("mfenum: source reader 0x%08lx\n", hr); continue; }
    for (DWORD t = 0;; t++) {
      IMFMediaType *mt = NULL;
      if (FAILED(IMFSourceReader_GetNativeMediaType(rd, MF_SOURCE_READER_FIRST_VIDEO_STREAM, t, &mt))) break;
      GUID sub; UINT64 size = 0;
      IMFMediaType_GetGUID(mt, &MF_MT_SUBTYPE, &sub);
      IMFMediaType_GetUINT64(mt, &MF_MT_FRAME_SIZE, &size);
      if (t < 12) printf("mfenum:   type %lu: %.4s %ux%u\n", t, (char *)&sub.Data1, (UINT32)(size >> 32), (UINT32)size);
      IMFMediaType_Release(mt);
    }
    int got = 0;
    for (int k = 0; k < 40 && got < 10; k++) {
      DWORD stream, flags; LONGLONG ts; IMFSample *s = NULL;
      hr = IMFSourceReader_ReadSample(rd, MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &stream, &flags, &ts, &s);
      if (FAILED(hr)) { printf("mfenum: ReadSample 0x%08lx\n", hr); break; }
      if (s) {
        DWORD bytes = 0; IMFSample_GetTotalLength(s, &bytes);
        if (got++ == 0) printf("mfenum:   first sample %lu bytes at %lld\n", bytes, ts);
        IMFSample_Release(s);
      }
    }
    printf("mfenum:   %d samples\n", got);
    IMFSourceReader_Release(rd);
    IMFMediaSource_Shutdown(src);
  }
  MFShutdown();
  return 0;
}
