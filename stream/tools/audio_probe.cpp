// audio_probe: lists the active outputs, whether each is a hardware or a virtual device, and the programs playing on
// it (WASAPI audio sessions). Used to see where a software mixer (Sonar, Voicemeeter...) sends its mix.
#include <windows.h>
#include <audiopolicy.h>
#include <endpointvolume.h>
#include <propsys.h>
#include <functiondiscoverykeys_devpkey.h>
#include <mmdeviceapi.h>
#include <psapi.h>
#include <wrl/client.h>

#include <cstdio>
#include <string>

using Microsoft::WRL::ComPtr;

static std::string Utf8(const wchar_t* w) {
  if (!w) return "";
  int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
  std::string s(n > 0 ? n - 1 : 0, '\0');
  if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
  return s;
}

static std::string Prop(IMMDevice* d, const PROPERTYKEY& k) {
  ComPtr<IPropertyStore> ps;
  PROPVARIANT v;
  PropVariantInit(&v);
  std::string s;
  if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, &ps)) && SUCCEEDED(ps->GetValue(k, &v)) && v.vt == VT_LPWSTR)
    s = Utf8(v.pwszVal);
  PropVariantClear(&v);
  return s;
}

static std::string ProcessName(DWORD pid) {
  if (pid == 0) return "system";
  HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!h) return "pid " + std::to_string(pid);
  wchar_t buf[MAX_PATH];
  DWORD n = MAX_PATH;
  std::string s = QueryFullProcessImageNameW(h, 0, buf, &n) ? Utf8(buf) : "pid " + std::to_string(pid);
  CloseHandle(h);
  size_t slash = s.find_last_of("\\/");
  return slash == std::string::npos ? s : s.substr(slash + 1);
}

int main() {
  SetConsoleOutputCP(CP_UTF8);
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  ComPtr<IMMDeviceEnumerator> en;
  if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) return 1;
  ComPtr<IMMDevice> def;
  std::string def_id;
  if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &def))) {
    LPWSTR id = nullptr;
    def->GetId(&id);
    def_id = Utf8(id);
    CoTaskMemFree(id);
  }
  // PKEY_Device_EnumeratorName: the bus the device hangs on (USB, HDAUDIO, BTHENUM... or ROOT/SWD for software).
  const PROPERTYKEY kEnumerator = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 24};
  ComPtr<IMMDeviceCollection> col;
  UINT n = 0;
  if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col))) col->GetCount(&n);
  for (UINT i = 0; i < n; i++) {
    ComPtr<IMMDevice> d;
    col->Item(i, &d);
    LPWSTR id = nullptr;
    d->GetId(&id);
    bool is_def = Utf8(id) == def_id;
    CoTaskMemFree(id);
    // Peak level over one second (the device's meter: what it plays, whoever sends it).
    float peak = 0;
    ComPtr<IAudioMeterInformation> meter;
    if (SUCCEEDED(d->Activate(__uuidof(IAudioMeterInformation), CLSCTX_ALL, nullptr, &meter)))
      for (int t = 0; t < 20; t++) {
        float p = 0;
        meter->GetPeakValue(&p);
        if (p > peak) peak = p;
        Sleep(50);
      }
    std::printf("%s[%s] peak %.3f  %s\n", is_def ? "* " : "  ", Prop(d.Get(), kEnumerator).c_str(), peak,
                Prop(d.Get(), PKEY_Device_FriendlyName).c_str());
    ComPtr<IAudioSessionManager2> mgr;
    ComPtr<IAudioSessionEnumerator> se;
    int count = 0;
    if (SUCCEEDED(d->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, &mgr)) &&
        SUCCEEDED(mgr->GetSessionEnumerator(&se)))
      se->GetCount(&count);
    for (int k = 0; k < count; k++) {
      ComPtr<IAudioSessionControl> c;
      ComPtr<IAudioSessionControl2> c2;
      if (FAILED(se->GetSession(k, &c)) || FAILED(c.As(&c2))) continue;
      AudioSessionState st = AudioSessionStateInactive;
      c->GetState(&st);
      DWORD pid = 0;
      c2->GetProcessId(&pid);
      std::printf("      %-8s %s\n", st == AudioSessionStateActive ? "active" : st == AudioSessionStateExpired ? "expired" : "idle",
                  ProcessName(pid).c_str());
    }
  }
  return 0;
}
