#include "audio.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <audioclient.h>
#include <audiopolicy.h>
#include <mmdeviceapi.h>
#include <propsys.h>
#include <functiondiscoverykeys_devpkey.h>
#include <wrl/client.h>

#include <algorithm>
#include <cctype>
#include <cmath>

using Microsoft::WRL::ComPtr;

namespace newlink {
namespace {

std::string Utf8(const wchar_t* w) {
  char b[512];
  WideCharToMultiByte(CP_UTF8, 0, w, -1, b, sizeof b, nullptr, nullptr);
  return b;
}

std::string Lower(std::string s) {
  for (auto& c : s) c = char(std::tolower(uint8_t(c)));
  return s;
}

std::string Name(IMMDevice* d) {
  ComPtr<IPropertyStore> ps;
  PROPVARIANT v;
  PropVariantInit(&v);
  std::string n;
  if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, &ps)) && SUCCEEDED(ps->GetValue(PKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR)
    n = Utf8(v.pwszVal);
  PropVariantClear(&v);
  return n;
}

// Render device whose name contains `match` (case-insensitive); the default output if match is empty or "*".
ComPtr<IMMDevice> FindRender(const std::string& match, std::string* name) {
  ComPtr<IMMDeviceEnumerator> en;
  if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) return nullptr;
  ComPtr<IMMDevice> dev;
  if (match.empty() || match == "*") {
    en->GetDefaultAudioEndpoint(eRender, eConsole, &dev);
  } else {
    ComPtr<IMMDeviceCollection> col;
    UINT n = 0;
    if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col))) col->GetCount(&n);
    for (UINT i = 0; i < n && !dev; i++) {
      ComPtr<IMMDevice> d;
      col->Item(i, &d);
      if (d && Lower(Name(d.Get())).find(Lower(match)) != std::string::npos) dev = d;
    }
  }
  if (dev && name) *name = Name(dev.Get());
  return dev;
}

bool IsFloat(const WAVEFORMATEX* f) {
  if (f->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) return true;
  if (f->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
    auto* x = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(f);
    return x->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
  }
  return false;
}

float SampleAt(const BYTE* data, const WAVEFORMATEX* f, size_t frame, int ch) {
  int c = ch < f->nChannels ? ch : f->nChannels - 1;
  size_t i = frame * f->nChannels + size_t(c);
  if (IsFloat(f)) return reinterpret_cast<const float*>(data)[i];
  if (f->wBitsPerSample == 16) return reinterpret_cast<const int16_t*>(data)[i] / 32768.0f;
  if (f->wBitsPerSample == 32) return reinterpret_cast<const int32_t*>(data)[i] / 2147483648.0f;
  return 0.0f;
}

int16_t ToS16(float v) { return int16_t(std::lround(std::clamp(v, -1.0f, 1.0f) * 32767.0f)); }

}  // namespace

std::vector<std::string> ListRenderDevices() {
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  std::vector<std::string> out;
  ComPtr<IMMDeviceEnumerator> en;
  ComPtr<IMMDeviceCollection> col;
  UINT n = 0;
  if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) &&
      SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col)))
    col->GetCount(&n);
  for (UINT i = 0; i < n; i++) {
    ComPtr<IMMDevice> d;
    col->Item(i, &d);
    if (d) out.push_back(Name(d.Get()));
  }
  return out;
}

std::string FindVirtualCable() {
  std::vector<std::string> devices = ListRenderDevices();
  for (const char* key : {"vb-audio virtual cable", "virtual audio cable"})
    for (const std::string& d : devices)
      if (Lower(d).find(key) != std::string::npos) return d;
  return "";
}

// ---- Stereo conversion and drift buffer ----

void StereoResampler::Configure(uint32_t rate, int channels, uint32_t mask) {
  step_ = double(rate ? rate : 48000) / 48000.0;
  channels_ = channels > 0 ? channels : 2;
  gain_l_.assign(size_t(channels_), 0.0f);
  gain_r_.assign(size_t(channels_), 0.0f);
  if (channels_ == 1) { gain_l_[0] = gain_r_[0] = 1.0f; Reset(); return; }
  if (mask == 0)  // no layout given: the usual one for that many channels
    mask = channels_ == 4 ? 0x33u : channels_ == 6 ? 0x3Fu : channels_ == 8 ? 0x63Fu : 0x3u;
  const float h = 0.7071f;
  // Speaker bits in channel order (ksmedia.h SPEAKER_*): FL FR FC LFE BL BR FLC FRC BC SL SR TC, then the top ones.
  const float kL[] = {1, 0, h, 0, h, 0, 1, 0, 0.5f, h, 0, 0, h, 0.5f, 0, h, 0.5f, 0};
  const float kR[] = {0, 1, h, 0, 0, h, 0, 1, 0.5f, 0, h, 0, 0, 0.5f, h, 0, 0.5f, h};
  int ch = 0;
  for (int bit = 0; bit < 18 && ch < channels_; bit++)
    if (mask & (1u << bit)) { gain_l_[size_t(ch)] = kL[bit]; gain_r_[size_t(ch)] = kR[bit]; ch++; }
  if (ch == 0) { gain_l_[0] = 1; gain_r_[1] = 1; }
  Reset();
}

void StereoResampler::Process(const float* in, size_t frames, std::vector<float>* out) {
  if (frames == 0) return;
  auto frame = [&](long i, float* l, float* r) {
    if (i < 0) { *l = last_l_; *r = last_r_; return; }
    const float* f = in + size_t(i) * size_t(channels_);
    float a = 0, b = 0;
    for (int c = 0; c < channels_; c++) { a += f[c] * gain_l_[size_t(c)]; b += f[c] * gain_r_[size_t(c)]; }
    *l = a;
    *r = b;
  };
  const double end = double(frames) - 1.0;
  for (; pos_ < end; pos_ += step_) {
    const long i = long(std::floor(pos_));
    const float t = float(pos_ - double(i));
    float l0, r0, l1, r1;
    frame(i, &l0, &r0);
    frame(i + 1, &l1, &r1);
    out->push_back(l0 + (l1 - l0) * t);
    out->push_back(r0 + (r1 - r0) * t);
  }
  frame(long(frames) - 1, &last_l_, &last_r_);
  pos_ -= double(frames);
}

void DriftBuffer::Push(const float* stereo, size_t frames) {
  std::lock_guard<std::mutex> l(mu_);
  q_.insert(q_.end(), stereo, stereo + frames * 2);
  const size_t kMax = 4800 * 2;  // 100 ms: the reader stopped or fell far behind, keep the newest 20 ms
  if (q_.size() > kMax) q_.erase(q_.begin(), q_.end() - 960 * 2);
}

size_t DriftBuffer::level() {
  std::lock_guard<std::mutex> l(mu_);
  return q_.size() / 2;
}

bool DriftBuffer::MixInto(float* mix, size_t frames) {
  std::lock_guard<std::mutex> l(mu_);
  const size_t have = q_.size() / 2, target = 2 * frames;  // 20 ms for 10 ms blocks
  if (!primed_) {
    if (have < target) return false;
    primed_ = true;
  }
  if (have < frames) {  // ran dry (the output went quiet or stalled): silent until 20 ms are queued again
    primed_ = false;
    return false;
  }
  if (have > 5 * frames) q_.erase(q_.begin(), q_.end() - long(target * 2));  // a burst after a stall
  const size_t now = q_.size() / 2;
  size_t take = frames;
  if (now > target + frames / 2) take = frames + 1;
  else if (now < target - frames / 2) take = frames - 1;
  for (size_t k = 0; k < frames; k++) {
    const double p = frames > 1 ? double(k) * double(take - 1) / double(frames - 1) : 0.0;
    const size_t i = size_t(p);
    const size_t j = std::min(i + 1, take - 1);
    const float t = float(p - double(i));
    mix[k * 2] += q_[i * 2] + (q_[j * 2] - q_[i * 2]) * t;
    mix[k * 2 + 1] += q_[i * 2 + 1] + (q_[j * 2 + 1] - q_[i * 2 + 1]) * t;
  }
  q_.erase(q_.begin(), q_.begin() + long(take * 2));
  return true;
}

// ---- Capture ----

namespace {

constexpr uint32_t kBlock = 480;  // 10 ms at 48 kHz

float ReadSample(const BYTE* data, const WAVEFORMATEX* f, size_t i) {
  if (IsFloat(f)) return reinterpret_cast<const float*>(data)[i];
  const int bytes = f->nBlockAlign / (f->nChannels ? f->nChannels : 1);
  if (bytes == 2) return reinterpret_cast<const int16_t*>(data)[i] / 32768.0f;
  if (bytes == 4) return float(reinterpret_cast<const int32_t*>(data)[i] / 2147483648.0);
  if (bytes == 3) {
    const BYTE* p = data + i * 3;
    const int32_t v = int32_t(uint32_t(p[0]) << 8 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 24);
    return float(v / 2147483648.0);
  }
  return 0.0f;
}

std::string DeviceId(IMMDevice* d) {
  LPWSTR id = nullptr;
  std::string s;
  if (SUCCEEDED(d->GetId(&id)) && id) s = Utf8(id);
  CoTaskMemFree(id);
  return s;
}

// The bus the device is on (PKEY_Device_EnumeratorName): USB, HDAUDIO, BTHENUM... for hardware, ROOT or SWD for
// software devices (virtual cables, mixers' inputs, streaming apps' speakers).
bool IsVirtual(IMMDevice* d) {
  const PROPERTYKEY kEnumerator = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 24};
  ComPtr<IPropertyStore> ps;
  PROPVARIANT v;
  PropVariantInit(&v);
  std::string e;
  if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, &ps)) && SUCCEEDED(ps->GetValue(kEnumerator, &v)) && v.vt == VT_LPWSTR)
    e = Lower(Utf8(v.pwszVal));
  PropVariantClear(&v);
  return e.empty() || e == "root" || e == "swd";
}

// A streaming app's virtual speakers (Virtual Desktop, Steam Link, ALVR, VIVE Business Streaming...): their sound goes
// to a headset that is not streaming, nowhere else, so it is never heard twice. SteamVR or the app itself often makes
// them the default output while the user streams with NewLink.
bool IsStreamingSpeakers(const std::string& name) {
  const std::string n = Lower(name);
  for (const char* key : {"virtual desktop", "steam streaming speakers", "alvr", "vive virtual audio", "oculus virtual audio",
                          "meta virtual audio", "pico virtual audio", "streaming assistant"})
    if (n.find(key) != std::string::npos) return true;
  return false;
}

// Whether another program has an active audio stream on the device (this process's own streams left out: the
// headset microphone it plays, SteamVR's own sound).
bool SomethingPlays(IMMDevice* d) {
  ComPtr<IAudioSessionManager2> mgr;
  ComPtr<IAudioSessionEnumerator> se;
  int n = 0;
  if (FAILED(d->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, &mgr)) ||
      FAILED(mgr->GetSessionEnumerator(&se)) || FAILED(se->GetCount(&n)))
    return false;
  const DWORD self = GetCurrentProcessId();
  for (int i = 0; i < n; i++) {
    ComPtr<IAudioSessionControl> c;
    ComPtr<IAudioSessionControl2> c2;
    AudioSessionState st = AudioSessionStateInactive;
    DWORD pid = 0;
    if (FAILED(se->GetSession(i, &c)) || FAILED(c->GetState(&st)) || st != AudioSessionStateActive) continue;
    if (SUCCEEDED(c.As(&c2)) && SUCCEEDED(c2->GetProcessId(&pid)) && pid == self) continue;
    return true;
  }
  return false;
}

std::vector<std::string> SplitSources(const std::string& s) {
  std::vector<std::string> out;
  size_t from = 0;
  while (from <= s.size()) {
    size_t bar = s.find('|', from);
    if (bar == std::string::npos) bar = s.size();
    if (bar > from) out.push_back(Lower(s.substr(from, bar - from)));
    from = bar + 1;
  }
  return out;
}

// Device-change notifications (outputs plugged, removed, default changed): the capture chooses again at once.
class Notifier : public IMMNotificationClient {
 public:
  explicit Notifier(std::atomic<bool>* flag) : flag_(flag) {}
  ULONG STDMETHODCALLTYPE AddRef() override { return ULONG(++refs_); }
  ULONG STDMETHODCALLTYPE Release() override { return ULONG(--refs_); }  // lives on AudioCapture::Run's stack
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
    if (iid == __uuidof(IUnknown) || iid == __uuidof(IMMNotificationClient)) {
      *out = static_cast<IMMNotificationClient*>(this);
      AddRef();
      return S_OK;
    }
    *out = nullptr;
    return E_NOINTERFACE;
  }
  HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { *flag_ = true; return S_OK; }
  HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { *flag_ = true; return S_OK; }
  HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { *flag_ = true; return S_OK; }
  HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
    if (flow == eRender && role == eConsole) *flag_ = true;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

 private:
  std::atomic<bool>* flag_;
  std::atomic<long> refs_{1};
};

int64_t NowMs() { return int64_t(GetTickCount64()); }

}  // namespace

// One output being captured: its own thread reads the loopback packets into `buffer`; reopened if it fails.
struct AudioCapture::Device {
  std::string id, name;
  DriftBuffer buffer;
  std::atomic<bool> running{true};
  std::thread th;
  int64_t wanted_ms = 0;  // last time the choice still wanted it
  std::function<void(const std::string&)> log;

  void Run() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool reported = false;
    StereoResampler rs;
    std::vector<float> in, out;
    const int wn = MultiByteToWideChar(CP_UTF8, 0, id.c_str(), -1, nullptr, 0);
    std::wstring wid(size_t(wn > 0 ? wn : 1), L'\0');
    if (wn > 0) MultiByteToWideChar(CP_UTF8, 0, id.c_str(), -1, wid.data(), wn);
    while (running) {
      ComPtr<IMMDeviceEnumerator> en;
      ComPtr<IMMDevice> dev;
      ComPtr<IAudioClient> ac;
      WAVEFORMATEX* fmt = nullptr;
      ComPtr<IAudioCaptureClient> cap;
      if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) ||
          FAILED(en->GetDevice(wid.c_str(), &dev)) ||
          FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &ac)) || FAILED(ac->GetMixFormat(&fmt)) ||
          FAILED(ac->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, 2'000'000, 0, fmt, nullptr)) ||
          FAILED(ac->GetService(IID_PPV_ARGS(&cap))) || FAILED(ac->Start())) {
        if (log && !reported) log("audio: cannot capture \"" + name + "\", retrying");
        reported = true;
        if (fmt) CoTaskMemFree(fmt);
        for (int i = 0; i < 20 && running; i++) Sleep(100);
        continue;
      }
      reported = false;
      uint32_t mask = 0;
      if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE) mask = reinterpret_cast<WAVEFORMATEXTENSIBLE*>(fmt)->dwChannelMask;
      rs.Configure(fmt->nSamplesPerSec, fmt->nChannels, mask);
      if (log)
        log("audio: capturing \"" + name + "\" (" + std::to_string(fmt->nSamplesPerSec) + " Hz, " +
            std::to_string(fmt->nChannels) + " channels)");
      bool lost = false;
      while (running) {
        UINT32 n = 0;
        if (FAILED(cap->GetNextPacketSize(&n))) { lost = true; break; }
        if (n == 0) { Sleep(2); continue; }
        BYTE* data = nullptr;
        UINT32 frames = 0;
        DWORD flags = 0;
        if (FAILED(cap->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) { lost = true; break; }
        const size_t count = size_t(frames) * fmt->nChannels;
        in.resize(count);
        const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
        for (size_t i = 0; i < count; i++) in[i] = silent ? 0.0f : ReadSample(data, fmt, i);
        cap->ReleaseBuffer(frames);
        out.clear();
        rs.Process(in.data(), frames, &out);
        buffer.Push(out.data(), out.size() / 2);
      }
      ac->Stop();
      CoTaskMemFree(fmt);
      if (lost && log) log("audio: lost \"" + name + "\", reopening");
      if (lost) for (int i = 0; i < 5 && running; i++) Sleep(100);
    }
    CoUninitialize();
  }
};

AudioCapture::AudioCapture() = default;
AudioCapture::~AudioCapture() { Stop(); }

bool AudioCapture::Start(const std::string& source, BlockFn fn, std::function<void(const std::string&)> log,
                         SourcesFn on_sources) {
  {
    std::lock_guard<std::mutex> l(source_mu_);
    source_ = source;
  }
  fn_ = std::move(fn);
  log_ = std::move(log);
  on_sources_ = std::move(on_sources);
  running_ = true;
  th_ = std::thread([this] { Run(); });
  return true;
}

void AudioCapture::SetSource(const std::string& source) {
  std::lock_guard<std::mutex> l(source_mu_);
  if (source == source_) return;
  source_ = source;
  changed_ = true;
}

void AudioCapture::Stop() {
  running_ = false;
  if (th_.joinable()) th_.join();
}

// Picks the outputs to capture and opens or closes their captures. In automatic mode an output that stops playing is
// kept 10 s (a pause between two sounds, a program reopening its stream).
void AudioCapture::Choose(void* enumerator, const std::string& source, bool force) {
  auto* en = static_cast<IMMDeviceEnumerator*>(enumerator);
  struct Out { std::string id, name; };
  std::vector<Out> all, want;
  ComPtr<IMMDeviceCollection> col;
  UINT n = 0;
  if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col))) col->GetCount(&n);
  const bool automatic = source.empty();
  for (UINT i = 0; i < n; i++) {
    ComPtr<IMMDevice> d;
    if (FAILED(col->Item(i, &d)) || !d) continue;
    Out o{DeviceId(d.Get()), Name(d.Get())};
    all.push_back(o);
    // Hardware outputs, and a streaming app's speakers, that a program plays on. Other virtual outputs (cables,
    // mixers' inputs) end up on a hardware one, captured there.
    if (automatic && (!IsVirtual(d.Get()) || IsStreamingSpeakers(o.name)) && SomethingPlays(d.Get())) want.push_back(o);
  }
  if (automatic && want.empty()) {
    ComPtr<IMMDevice> d;
    if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &d)) && d) want.push_back({DeviceId(d.Get()), Name(d.Get())});
  }
  if (!automatic && source != "off")
    for (const std::string& p : SplitSources(source)) {  // a full name, else the first output whose name contains it
      const Out* hit = nullptr;
      for (const Out& o : all) if (Lower(o.name) == p) { hit = &o; break; }
      if (!hit) for (const Out& o : all) if (Lower(o.name).find(p) != std::string::npos) { hit = &o; break; }
      if (hit && std::none_of(want.begin(), want.end(), [&](const Out& w) { return w.id == hit->id; })) want.push_back(*hit);
    }
  const int64_t now = NowMs();
  for (const Out& w : want) {
    auto it = std::find_if(devices_.begin(), devices_.end(), [&](const std::unique_ptr<Device>& d) { return d->id == w.id; });
    if (it != devices_.end()) { (*it)->wanted_ms = now; continue; }
    auto d = std::make_unique<Device>();
    d->id = w.id;
    d->name = w.name;
    d->wanted_ms = now;
    d->log = log_;
    Device* raw = d.get();
    d->th = std::thread([raw] { raw->Run(); });
    devices_.push_back(std::move(d));
  }
  for (auto it = devices_.begin(); it != devices_.end();) {
    const bool present = std::any_of(all.begin(), all.end(), [&](const Out& o) { return o.id == (*it)->id; });
    const bool keep = present && (*it)->wanted_ms == now ? true
                    : present && automatic && !force && now - (*it)->wanted_ms < 10'000;
    if (keep) { ++it; continue; }
    (*it)->running = false;
    if ((*it)->th.joinable()) (*it)->th.join();
    it = devices_.erase(it);
  }
  std::vector<std::string> names;
  std::string joined;
  for (const auto& d : devices_) {
    names.push_back(d->name);
    joined += (joined.empty() ? "" : " + ") + d->name;
  }
  if (joined != chosen_) {
    chosen_ = joined;
    if (log_)
      log_("audio: sending " + (joined.empty() ? std::string("nothing") : "\"" + joined + "\"") + " to the headset" +
           (automatic ? " (automatic)" : ""));
    if (on_sources_) on_sources_(names);
  }
}

void AudioCapture::Run() {
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  ComPtr<IMMDeviceEnumerator> en;
  CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en));
  Notifier notifier(&changed_);
  if (en) en->RegisterEndpointNotificationCallback(&notifier);
  // The 10 ms clock: a high-resolution waitable timer where Windows has one (Windows 10 1803 and later).
  HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */,
                                        TIMER_ALL_ACCESS);
  if (!timer) timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
  LARGE_INTEGER freq, t0;
  QueryPerformanceFrequency(&freq);
  QueryPerformanceCounter(&t0);
  int64_t blocks = 0, next_choice = 0;
  bool first = true;
  std::string last_source;
  std::vector<float> mix(kBlock * 2);
  std::vector<int16_t> pcm(kBlock * 2);
  while (running_) {
    const int64_t now_ms = NowMs();
    std::string source;
    {
      std::lock_guard<std::mutex> l(source_mu_);
      source = source_;
    }
    const bool force = !first && source != last_source;
    if (en && (changed_.exchange(false) || force || first || now_ms >= next_choice)) {
      Choose(en.Get(), source, force);
      last_source = source;
      first = false;
      next_choice = now_ms + 1000;
    }
    std::fill(mix.begin(), mix.end(), 0.0f);
    for (auto& d : devices_) d->buffer.MixInto(mix.data(), kBlock);
    for (size_t i = 0; i < mix.size(); i++) pcm[i] = ToS16(mix[i]);
    fn_(pcm.data(), kBlock);
    blocks++;
    // Wait for the next 10 ms mark; after a long stall (machine asleep, debugger) the clock starts again from now.
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    int64_t due = t0.QuadPart + blocks * freq.QuadPart / 100;
    if (now.QuadPart - due > freq.QuadPart / 10) { t0 = now; blocks = 0; due = now.QuadPart; }
    const int64_t wait_100ns = (due - now.QuadPart) * 10'000'000 / freq.QuadPart;
    if (wait_100ns > 0) {
      LARGE_INTEGER rel;
      rel.QuadPart = -wait_100ns;
      if (timer && SetWaitableTimer(timer, &rel, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, 50);
      else Sleep(DWORD(wait_100ns / 10'000));
    }
  }
  for (auto& d : devices_) { d->running = false; if (d->th.joinable()) d->th.join(); }
  devices_.clear();
  chosen_.clear();
  if (en) en->UnregisterEndpointNotificationCallback(&notifier);
  if (timer) CloseHandle(timer);
  en.Reset();
  CoUninitialize();
}

bool AudioPlayback::Start(const std::string& match, std::function<void(const std::string&)> log) {
  match_ = match;
  log_ = std::move(log);
  running_ = true;
  th_ = std::thread([this] { Run(); });
  return true;
}

void AudioPlayback::Stop() {
  running_ = false;
  if (th_.joinable()) th_.join();
}

void AudioPlayback::Push(const int16_t* pcm, size_t frames) {
  std::lock_guard<std::mutex> l(mu_);
  queue_.insert(queue_.end(), pcm, pcm + frames * 2);
  const size_t kMax = 48000 / 10 * 2;  // keep at most 100 ms
  if (queue_.size() > kMax) queue_.erase(queue_.begin(), queue_.begin() + long(queue_.size() - kMax / 2));
}

void AudioPlayback::Run() {
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  // Reopened until it works and whenever the device goes away, as for the capture.
  bool reported = false;
  while (running_ && !match_.empty()) {
    std::string name;
    ComPtr<IMMDevice> dev = FindRender(match_, &name);
    ComPtr<IAudioClient> ac;
    WAVEFORMATEX* fmt = nullptr;
    ComPtr<IAudioRenderClient> rc;
    UINT32 buf_frames = 0;
    if (!dev || FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &ac)) ||
        FAILED(ac->GetMixFormat(&fmt)) || FAILED(ac->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 400'000, 0, fmt, nullptr)) ||
        FAILED(ac->GetBufferSize(&buf_frames)) || FAILED(ac->GetService(IID_PPV_ARGS(&rc))) || FAILED(ac->Start())) {
      if (log_ && !reported) log_("audio: microphone output device \"" + match_ + "\" not available, retrying");
      reported = true;
      if (fmt) CoTaskMemFree(fmt);
      for (int i = 0; i < 20 && running_; i++) Sleep(100);
      continue;
    }
    reported = false;
    if (log_) log_("audio: headset microphone played on \"" + name + "\"");
    const double step = 48000.0 / double(fmt->nSamplesPerSec);
    double pos = 0;
    bool flt = IsFloat(fmt);
    bool lost = false;
    while (running_) {
      Sleep(5);
      UINT32 pad = 0;
      if (FAILED(ac->GetCurrentPadding(&pad))) { lost = true; break; }
      UINT32 room = buf_frames - pad;
      std::lock_guard<std::mutex> l(mu_);
      size_t have = queue_.size() / 2;
      UINT32 n = UINT32(std::min<double>(room, have / step));
      if (n == 0) continue;
      BYTE* out = nullptr;
      if (FAILED(rc->GetBuffer(n, &out))) { lost = true; break; }
      for (UINT32 i = 0; i < n; i++, pos += step) {
        size_t s = std::min(size_t(pos), have - 1);
        for (int c = 0; c < fmt->nChannels; c++) {
          float v = queue_[s * 2 + (c & 1)] / 32768.0f;
          if (flt) reinterpret_cast<float*>(out)[i * fmt->nChannels + c] = v;
          else if (fmt->wBitsPerSample == 16) reinterpret_cast<int16_t*>(out)[i * fmt->nChannels + c] = ToS16(v);
        }
      }
      rc->ReleaseBuffer(n, 0);
      size_t used = std::min(size_t(pos), have);
      queue_.erase(queue_.begin(), queue_.begin() + long(used * 2));
      pos -= double(used);
    }
    ac->Stop();
    CoTaskMemFree(fmt);
    if (lost && log_) log_("audio: lost \"" + name + "\", reopening");
    if (lost) for (int i = 0; i < 5 && running_; i++) Sleep(100);
  }
  CoUninitialize();
}

}  // namespace newlink
