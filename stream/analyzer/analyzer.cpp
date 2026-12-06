// newlink_analyzer: NewLink's performance analysis. Measures what this PC can stream, so the app can recommend
// settings and warn about the ones beyond it:
//   - the PC: graphics adapters (video memory, driver), processor, memory, Windows build;
//   - the GPU's hardware video encoders (Media Foundation): HEVC, H.264, AV1, HEVC 10-bit, and the encoder settings
//     they take (per-block QP map, buffer size, QP limits...);
//   - for each encoded size and refresh rate: both eyes encoded at the real frame rate, as the driver does, on a
//     moving test picture (dark gradients, thin black lines, fine detail), timing every frame;
//   - for each size: the picture quality (the stream decoded again and compared with the source: PSNR, overall and in
//     the dark areas).
// The result is a JSON file. Progress lines on stdout: "progress <done> <total> <step>".
//   newlink_analyzer --out <file.json> [--sizes 1408,1792,...] [--fps 72,90,120] [--bitrate <Mb/s>] [--seconds <s>]
//                    [--no-quality]
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <timeapi.h>
#include <codecapi.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <strmif.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "../src/encoder_mf.h"

using Microsoft::WRL::ComPtr;
using namespace newlink;
using Clock = std::chrono::steady_clock;

namespace {

// ---------------------------------------------------------------------------------------------------------------- JSON

std::string Esc(const std::string& s) {
  std::string o;
  for (char ch : s) {
    if (ch == '"' || ch == '\\') { o += '\\'; o += ch; }
    else if (static_cast<unsigned char>(ch) < 0x20) o += ' ';
    else o += ch;
  }
  return o;
}

std::string Str(const std::string& s) { return "\"" + Esc(s) + "\""; }

std::string Num(double v, int decimals = 2) {
  if (!std::isfinite(v)) return "null";
  char b[48];
  std::snprintf(b, sizeof b, "%.*f", decimals, v);
  return b;
}

std::string Narrow(const wchar_t* w) {
  std::string s;
  if (!w) return s;
  int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
  if (n > 1) {
    s.resize(size_t(n - 1));
    WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
  }
  return s;
}

std::string HrText(HRESULT hr) {
  char b[16];
  std::snprintf(b, sizeof b, "0x%08lX", static_cast<unsigned long>(hr));
  return b;
}

void Progress(int done, int total, const std::string& step) {
  std::printf("progress %d %d %s\n", done, total, step.c_str());
  std::fflush(stdout);
}

// -------------------------------------------------------------------------------------------------------------- the PC

std::string RegString(HKEY root, const wchar_t* key, const wchar_t* value) {
  wchar_t buf[256];
  DWORD size = sizeof buf;
  if (RegGetValueW(root, key, value, RRF_RT_REG_SZ, nullptr, buf, &size) != ERROR_SUCCESS) return "";
  return Narrow(buf);
}

struct Adapter {
  ComPtr<IDXGIAdapter1> adapter;
  DXGI_ADAPTER_DESC1 desc{};
  std::string driver;
};

std::vector<Adapter> Adapters() {
  std::vector<Adapter> out;
  ComPtr<IDXGIFactory1> f;
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) return out;
  ComPtr<IDXGIAdapter1> a;
  for (UINT i = 0; f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; i++, a.Reset()) {
    Adapter ad;
    ad.adapter = a;
    a->GetDesc1(&ad.desc);
    if (ad.desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
    // A GPU can be listed twice (a laptop with a MUX switch): the same name and memory is the same GPU.
    bool seen = false;
    for (const Adapter& o : out)
      seen = seen || (!wcscmp(o.desc.Description, ad.desc.Description) && o.desc.DedicatedVideoMemory == ad.desc.DedicatedVideoMemory);
    if (seen) continue;
    LARGE_INTEGER v{};
    if (SUCCEEDED(a->CheckInterfaceSupport(__uuidof(IDXGIDevice), &v))) {
      char b[48];
      std::snprintf(b, sizeof b, "%u.%u.%u.%u", unsigned(HIWORD(v.HighPart)), unsigned(LOWORD(v.HighPart)),
                    unsigned(HIWORD(v.LowPart)), unsigned(LOWORD(v.LowPart)));
      ad.driver = b;
    }
    out.push_back(ad);
  }
  return out;
}

const char* VendorName(UINT id) {
  switch (id) {
    case 0x10DE: return "NVIDIA";
    case 0x1002: case 0x1022: return "AMD";
    case 0x8086: return "Intel";
    case 0x1414: return "Microsoft";
    default: return "other";
  }
}

std::string SystemJson(const std::vector<Adapter>& adapters, int chosen) {
  std::string j = "{";
  j += "\"cpu\":" + Str(RegString(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"ProcessorNameString"));
  SYSTEM_INFO si{};
  GetSystemInfo(&si);
  j += ",\"logicalProcessors\":" + std::to_string(si.dwNumberOfProcessors);
  MEMORYSTATUSEX ms{};
  ms.dwLength = sizeof ms;
  GlobalMemoryStatusEx(&ms);
  j += ",\"memoryGB\":" + Num(double(ms.ullTotalPhys) / (1024.0 * 1024 * 1024), 1);
  j += ",\"windowsBuild\":" + Str(RegString(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"CurrentBuild"));
  j += ",\"gpus\":[";
  for (size_t i = 0; i < adapters.size(); i++) {
    const Adapter& a = adapters[i];
    if (i) j += ",";
    j += "{\"name\":" + Str(Narrow(a.desc.Description)) + ",\"vendor\":" + Str(VendorName(a.desc.VendorId)) +
         ",\"vramMB\":" + std::to_string(a.desc.DedicatedVideoMemory / (1024 * 1024)) +
         ",\"driver\":" + Str(a.driver) + ",\"tested\":" + (int(i) == chosen ? "true" : "false") + "}";
  }
  return j + "]}";
}

// ----------------------------------------------------------------------------------------------- encoder capabilities

std::vector<ComPtr<IMFActivate>> Encoders(const DXGI_ADAPTER_DESC1& ad, const GUID& subtype) {
  std::vector<ComPtr<IMFActivate>> out;
  MFT_REGISTER_TYPE_INFO in{MFMediaType_Video, MFVideoFormat_NV12};
  MFT_REGISTER_TYPE_INFO ot{MFMediaType_Video, subtype};
  IMFActivate** acts = nullptr;
  UINT32 count = 0;
  ComPtr<IMFAttributes> filter;
  MFCreateAttributes(&filter, 1);
  filter->SetBlob(MFT_ENUM_ADAPTER_LUID, reinterpret_cast<const UINT8*>(&ad.AdapterLuid), sizeof ad.AdapterLuid);
  if (FAILED(MFTEnum2(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, &in, &ot,
                      filter.Get(), &acts, &count))) return out;
  for (UINT32 i = 0; i < count; i++) {
    out.push_back(acts[i]);
    acts[i]->Release();
  }
  CoTaskMemFree(acts);
  return out;
}

std::string MftName(IMFActivate* a) {
  wchar_t* w = nullptr;
  UINT32 n = 0;
  std::string s = "?";
  if (SUCCEEDED(a->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &w, &n))) {
    s = Narrow(w);
    CoTaskMemFree(w);
  }
  return s;
}

ComPtr<IMFMediaType> VideoType(const GUID& subtype, int size, int fps) {
  ComPtr<IMFMediaType> t;
  MFCreateMediaType(&t);
  t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
  t->SetGUID(MF_MT_SUBTYPE, subtype);
  MFSetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, size, size);
  MFSetAttributeRatio(t.Get(), MF_MT_FRAME_RATE, fps, 1);
  MFSetAttributeRatio(t.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
  t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
  return t;
}

// One encoder MFT, opened on the device, for asking what it takes.
struct Probe {
  ComPtr<IMFTransform> mft;
  ComPtr<ICodecAPI> codec;
  ComPtr<IMFDXGIDeviceManager> manager;
  IMFActivate* act = nullptr;
  bool Open(IMFActivate* a, ID3D11Device* dev) {
    act = a;
    if (FAILED(a->ActivateObject(IID_PPV_ARGS(&mft)))) return false;
    ComPtr<IMFAttributes> at;
    if (SUCCEEDED(mft->GetAttributes(&at))) {
      UINT32 async = 0;
      if (SUCCEEDED(at->GetUINT32(MF_TRANSFORM_ASYNC, &async)) && async) at->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
    }
    UINT token = 0;
    if (SUCCEEDED(MFCreateDXGIDeviceManager(&token, &manager)) && SUCCEEDED(manager->ResetDevice(dev, token)))
      mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(manager.Get()));
    mft.As(&codec);
    return true;
  }
  ~Probe() {
    if (mft) mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, 0);
    codec.Reset();
    mft.Reset();
    if (act) act->ShutdownObject();
  }
};

// Whether the encoder takes the output profile and then the input format, e.g. HEVC Main10 from P010.
std::string TryFormat(IMFActivate* a, ID3D11Device* dev, const GUID& out_subtype, UINT32 profile, const GUID& in_subtype) {
  Probe p;
  if (!p.Open(a, dev)) return "activate failed";
  ComPtr<IMFMediaType> ot = VideoType(out_subtype, 1792, 90);
  ot->SetUINT32(MF_MT_AVG_BITRATE, 100000000);
  if (profile) ot->SetUINT32(MF_MT_MPEG2_PROFILE, profile);
  HRESULT hr = p.mft->SetOutputType(0, ot.Get(), 0);
  if (FAILED(hr)) return "output refused " + HrText(hr);
  hr = p.mft->SetInputType(0, VideoType(in_subtype, 1792, 90).Get(), 0);
  if (FAILED(hr)) return "input refused " + HrText(hr);
  ComPtr<IMFMediaType> cur;
  UINT32 got = 0;
  if (profile && SUCCEEDED(p.mft->GetOutputCurrentType(0, &cur)) && SUCCEEDED(cur->GetUINT32(MF_MT_MPEG2_PROFILE, &got)) &&
      got != profile)
    return "profile changed to " + std::to_string(got);
  return "ok";
}

std::string QpSettings(ICodecAPI* c, const GUID& g) {
  if (c->IsSupported(&g) != S_OK) return "null";
  VARIANT v;
  VariantInit(&v);
  HRESULT hr = c->GetValue(&g, &v);
  if (FAILED(hr)) return Str("supported, read failed " + HrText(hr));
  std::string j = "\"supported\"";
  if (v.vt == (VT_ARRAY | VT_UI1) && v.parray) {
    void* data = nullptr;
    const ULONG n = v.parray->rgsabound[0].cElements;
    if (n >= sizeof(InputQPSettings) && SUCCEEDED(SafeArrayAccessData(v.parray, &data))) {
      InputQPSettings s;
      std::memcpy(&s, data, sizeof s);
      SafeArrayUnaccessData(v.parray);
      j = "{\"minBlock\":" + std::to_string(s.minBlockSize) + ",\"maxBlock\":" + std::to_string(s.maxBlockSize) +
          ",\"min\":" + std::to_string(s.minValue) + ",\"max\":" + std::to_string(s.maxValue) + "}";
    }
  }
  VariantClear(&v);
  return j;
}

std::string CapabilitiesJson(const DXGI_ADAPTER_DESC1& ad, ID3D11Device* dev) {
  struct Codec { const char* name; GUID subtype; };
  const Codec codecs[] = {{"hevc", MFVideoFormat_HEVC}, {"h264", MFVideoFormat_H264}, {"av1", MFVideoFormat_AV1}};
  std::string j = "{";
  ComPtr<IMFActivate> hevc;
  for (const Codec& c : codecs) {
    std::vector<ComPtr<IMFActivate>> e = Encoders(ad, c.subtype);
    if (j.size() > 1) j += ",";
    j += "\"" + std::string(c.name) + "\":" + (e.empty() ? "null" : Str(MftName(e[0].Get())));
    if (c.subtype == MFVideoFormat_HEVC && !e.empty()) hevc = e[0];
  }
  if (hevc) {
    j += ",\"hevc10bitP010\":" + Str(TryFormat(hevc.Get(), dev, MFVideoFormat_HEVC, eAVEncH265VProfile_Main_420_10, MFVideoFormat_P010));
    j += ",\"hevc10bitNv12\":" + Str(TryFormat(hevc.Get(), dev, MFVideoFormat_HEVC, eAVEncH265VProfile_Main_420_10, MFVideoFormat_NV12));
    Probe p;
    if (p.Open(hevc.Get(), dev) && p.codec) {
      struct Prop { const char* name; GUID g; };
      const Prop props[] = {
          {"lowLatency", CODECAPI_AVLowLatencyMode},
          {"rateControlMode", CODECAPI_AVEncCommonRateControlMode},
          {"bufferSize", CODECAPI_AVEncCommonBufferSize},
          {"qualityVsSpeed", CODECAPI_AVEncCommonQualityVsSpeed},
          {"quality", CODECAPI_AVEncCommonQuality},
          {"minQp", CODECAPI_AVEncVideoMinQP},
          {"maxQp", CODECAPI_AVEncVideoMaxQP},
          {"adaptiveMode", CODECAPI_AVEncAdaptiveMode},
          {"contentType", CODECAPI_AVEncVideoContentType},
          {"roi", CODECAPI_AVEncVideoROIEnabled},
          {"temporalLayers", CODECAPI_AVEncVideoTemporalLayerCount},
          {"sliceControl", CODECAPI_AVEncSliceControlMode},
          {"intraRefresh", CODECAPI_AVEncVideoGradualIntraRefresh},
          {"forceKeyFrame", CODECAPI_AVEncVideoForceKeyFrame},
          {"outputQpMap", CODECAPI_AVEncVideoOutputQPMapBlockSize},
      };
      j += ",\"hevcSettings\":{";
      bool first = true;
      for (const Prop& pr : props) {
        j += std::string(first ? "" : ",") + "\"" + pr.name + "\":" + (p.codec->IsSupported(&pr.g) == S_OK ? "true" : "false");
        first = false;
      }
      j += "},\"hevcDeltaQpMap\":" + QpSettings(p.codec.Get(), CODECAPI_AVEncVideoInputDeltaQPBlockSettings);
      j += ",\"hevcAbsoluteQpMap\":" + QpSettings(p.codec.Get(), CODECAPI_AVEncVideoInputAbsoluteQPBlockSettings);
    }
  }
  return j + "}";
}

// ------------------------------------------------------------------------------------------------------- test picture

// A world twice the eye size, panned like a turning head: a dark gradient sky on top (where streams show their
// artifacts), a grey floor crossed by thin black lines (the SteamVR floor), small high-contrast text-like marks and
// fine textured detail. The eyes look at it 40 px apart.
std::vector<uint32_t> MakeWorld(int w, int h) {
  std::vector<uint32_t> px(size_t(w) * h);
  uint32_t seed = 12345;
  auto rnd = [&seed] { seed = seed * 1664525u + 1013904223u; return seed >> 8; };
  // Value noise on a coarse grid, for the textured part.
  const int g = 64, gw = w / g + 2, gh = h / g + 2;
  std::vector<float> grid(size_t(gw) * gh);
  for (float& v : grid) v = float(rnd() & 0xFFFF) / 65535.0f;
  auto noise = [&](int x, int y) {
    const int gx = x / g, gy = y / g;
    const float fx = float(x % g) / g, fy = float(y % g) / g;
    const float a = grid[size_t(gy) * gw + gx], b = grid[size_t(gy) * gw + gx + 1];
    const float c = grid[size_t(gy + 1) * gw + gx], d = grid[size_t(gy + 1) * gw + gx + 1];
    return (a * (1 - fx) + b * fx) * (1 - fy) + (c * (1 - fx) + d * fx) * fy;
  };
  for (int y = 0; y < h; y++) {
    for (int x = 0; x < w; x++) {
      float r, gg, b;
      const float fy = float(y) / h;
      // Per-pixel detail, as game textures shown 1:1 have (grain, foliage, gravel).
      const float grain = float(int(rnd() & 63) - 32);
      if (fy < 0.2f) {
        // Dark sky: 2 to 30 (sRGB 8-bit) with a slight dither, the gradients that band.
        const float v = 2.0f + 28.0f * fy / 0.2f + grain / 64.0f;
        r = v * 0.8f; gg = v * 0.9f; b = v * 1.2f;
      } else if (fy < 0.35f) {
        // Dark textured area (trees at night, a cave wall): low contrast detail where streams lose most.
        const float v = 8.0f + 22.0f * noise(x, y) + grain * 0.25f;
        r = v * 0.9f; gg = v; b = v * 1.1f;
      } else if (fy < 0.65f) {
        // Textured band: coloured fine detail, plus text-like marks.
        const float n = noise(x, y) * 0.6f + noise(x * 4 % w, y * 4 % h) * 0.4f;
        r = 60 + 150 * n + grain; gg = 50 + 120 * (1 - n) + grain; b = 40 + 100 * n * n + grain;
        if ((x / 6) % 9 < 5 && (y / 10) % 3 == 0 && ((x / 54 + y / 30) & 3) && (rnd() & 7) < 5) r = gg = b = 235;
      } else {
        // Floor: mid grey with thin black lines every 48 px, and diagonals.
        const float v = 120 + 20 * noise(x, y) + grain * 0.4f;
        r = gg = b = v;
        if (x % 48 == 0 || y % 48 == 0 || (x + y) % 96 == 0) r = gg = b = 8;
      }
      auto c8 = [](float v) { return uint32_t(std::min(255.0f, std::max(0.0f, v))); };
      px[size_t(y) * w + x] = 0xFF000000u | (c8(b) << 16) | (c8(gg) << 8) | c8(r);
    }
  }
  return px;
}

// Where an eye looks in the world at frame k: a head turning left-right and up-down, up to about 28 px a frame.
RECT View(int k, int size, int world, int eye, int fps) {
  const double t = double(k) / fps;
  const double span = (world - size - 48) / 2.0;
  const double cx = span + span * std::sin(t * 1.3) * 0.95;
  const double cy = span + span * std::sin(t * 0.9 + 1.0) * 0.6;
  const int x = int(cx) + eye * 40, y = int(cy);
  return RECT{x, y, x + size, y + size};
}

// ------------------------------------------------------------------------------------------------------- timed runs

struct RunResult {
  int size = 0, fps = 0;
  bool ok = false;
  std::string error;
  int frames = 0, late = 0, dropped = 0;
  double avg = 0, p50 = 0, p95 = 0, p99 = 0, max = 0, mbps = 0;
  double busy_avg = 0, busy_p99 = 0;   // time an eye's encoder is busy with a frame (the throughput)
};

double Percentile(std::vector<double> v, double p) {
  if (v.empty()) return NAN;
  std::sort(v.begin(), v.end());
  return v[std::min(v.size() - 1, size_t(p * (v.size() - 1) + 0.5))];
}

// Both eyes, each on its own thread with its own encoder (as the driver), paced at the frame rate. A frame's latency is
// from the moment it was due to the end of its encoding (conversion to NV12 included): above the frame time it is late
// (more latency, still shown). Its busy time is from the start to the end of its encoding: when that stays above the
// frame time the eye falls behind and, more than a frame behind, skips frames as the driver would (stutter).
RunResult TimedRun(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* world, int world_size, int size, int fps,
                   int bitrate_mbps, double seconds) {
  RunResult r;
  r.size = size;
  r.fps = fps;
  const int frames = int(seconds * fps);
  const int warmup = fps / 2;
  const auto interval = std::chrono::duration<double>(1.0 / fps);
  std::vector<double> times[2], busy[2];
  size_t bytes[2] = {0, 0};
  int late[2] = {0, 0}, dropped[2] = {0, 0};
  std::string errors[2];
  std::atomic<int> ready{0};
  const Clock::time_point t0 = Clock::now() + std::chrono::milliseconds(300);
  auto eye_thread = [&](int e) {
    Nv12Converter conv;
    MfEncoder enc;
    EncoderConfig ec;
    ec.width = ec.height = size;
    ec.fps = fps;
    ec.bitrate_kbps = bitrate_mbps * 1000 / 2;   // the bitrate is for both eyes
    ec.hevc = true;
    std::string err;
    if (!conv.Init(dev, ctx, world_size, world_size, DXGI_FORMAT_R8G8B8A8_UNORM, size, size, &err) ||
        !enc.Init(dev, ec, &err)) {
      errors[e] = err;
      ready++;
      return;
    }
    ready++;
    std::vector<uint8_t> out;
    for (int k = 0; k < frames; k++) {
      const Clock::time_point due = t0 + std::chrono::duration_cast<Clock::duration>(interval * k);
      Clock::time_point now = Clock::now();
      if (now < due) {
        const auto wait = due - now;
        if (wait > std::chrono::milliseconds(2)) std::this_thread::sleep_for(wait - std::chrono::milliseconds(1));
        while (Clock::now() < due) std::this_thread::yield();
      } else if (now - due > interval && k > warmup) {
        dropped[e]++;   // more than a frame behind: this frame is skipped
        continue;
      }
      const RECT v = View(k, size, world_size, e, fps);
      const Clock::time_point begin = Clock::now();
      ID3D11Texture2D* nv12 = conv.Convert(world, &v);
      if (!nv12 || !enc.Encode(nv12, int64_t(k) * 10'000'000 / fps, k == 0, out)) {
        errors[e] = "encoding failed";
        return;
      }
      const Clock::time_point end = Clock::now();
      const double ms = std::chrono::duration<double, std::milli>(end - due).count();
      if (k >= warmup) {
        times[e].push_back(ms);
        busy[e].push_back(std::chrono::duration<double, std::milli>(end - begin).count());
        bytes[e] += out.size();
        if (ms > 1000.0 / fps) late[e]++;
      }
    }
  };
  std::thread a(eye_thread, 0), b(eye_thread, 1);
  a.join();
  b.join();
  if (!errors[0].empty() || !errors[1].empty()) {
    r.error = !errors[0].empty() ? errors[0] : errors[1];
    return r;
  }
  std::vector<double> all = times[0];
  all.insert(all.end(), times[1].begin(), times[1].end());
  r.frames = int(frames - warmup) * 2;
  r.late = late[0] + late[1];
  r.dropped = dropped[0] + dropped[1];
  double sum = 0;
  for (double t : all) sum += t;
  r.avg = all.empty() ? NAN : sum / all.size();
  r.p50 = Percentile(all, 0.50);
  r.p95 = Percentile(all, 0.95);
  r.p99 = Percentile(all, 0.99);
  r.max = all.empty() ? NAN : *std::max_element(all.begin(), all.end());
  const double secs = double(frames - warmup) / fps;
  r.mbps = (bytes[0] + bytes[1]) * 8.0 / secs / 1e6;
  std::vector<double> all_busy = busy[0];
  all_busy.insert(all_busy.end(), busy[1].begin(), busy[1].end());
  double bsum = 0;
  for (double t : all_busy) bsum += t;
  r.busy_avg = all_busy.empty() ? NAN : bsum / all_busy.size();
  r.busy_p99 = Percentile(all_busy, 0.99);
  // Kept up: at most 1 % of frames skipped, and even the slowest 1 % encoded within the frame time.
  r.ok = r.dropped <= r.frames / 100 && r.busy_p99 <= 1000.0 / fps;
  return r;
}

// ---------------------------------------------------------------------------------------------------------- quality

// Software or hardware HEVC decoder (Media Foundation), used synchronously to decode the test stream again.
struct Decoder {
  ComPtr<IMFTransform> mft;
  ComPtr<IMFActivate> act;
  int size = 0;
  UINT32 stride = 0, height = 0;
  std::string name;
  bool Init(int s, std::string* err) {
    size = s;
    MFT_REGISTER_TYPE_INFO in{MFMediaType_Video, MFVideoFormat_HEVC};
    MFT_REGISTER_TYPE_INFO out{MFMediaType_Video, MFVideoFormat_NV12};
    IMFActivate** acts = nullptr;
    UINT32 n = 0;
    if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER, &in, &out,
                         &acts, &n)) || !n) {
      *err = "no HEVC decoder on this PC (HEVC Video Extensions not installed)";
      if (acts) CoTaskMemFree(acts);
      return false;
    }
    act = acts[0];
    for (UINT32 i = 0; i < n; i++) acts[i]->Release();
    CoTaskMemFree(acts);
    name = MftName(act.Get());
    HRESULT hr = act->ActivateObject(IID_PPV_ARGS(&mft));
    if (FAILED(hr)) { *err = "decoder activation " + HrText(hr); return false; }
    ComPtr<IMFAttributes> at;
    if (SUCCEEDED(mft->GetAttributes(&at))) at->SetUINT32(MF_LOW_LATENCY, TRUE);
    hr = mft->SetInputType(0, VideoType(MFVideoFormat_HEVC, s, 90).Get(), 0);
    if (FAILED(hr)) { *err = "decoder input type " + HrText(hr); return false; }
    if (!PickOutput()) { *err = "decoder output type"; return false; }
    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    return true;
  }
  bool PickOutput() {
    for (DWORD i = 0;; i++) {
      ComPtr<IMFMediaType> t;
      if (FAILED(mft->GetOutputAvailableType(0, i, &t))) return false;
      GUID sub{};
      t->GetGUID(MF_MT_SUBTYPE, &sub);
      if (sub != MFVideoFormat_NV12) continue;
      if (FAILED(mft->SetOutputType(0, t.Get(), 0))) return false;
      UINT32 w = 0, h = 0;
      MFGetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, &w, &h);
      stride = MFGetAttributeUINT32(t.Get(), MF_MT_DEFAULT_STRIDE, w);
      if (int(stride) < size) stride = w;
      height = h;
      return true;
    }
  }
  ~Decoder() {
    mft.Reset();
    if (act) act->ShutdownObject();
  }
  // Feeds one access unit; appends the luma planes of the frames that came out.
  bool Feed(const std::vector<uint8_t>& au, int64_t t, std::vector<std::vector<uint8_t>>* frames) {
    ComPtr<IMFMediaBuffer> buf;
    if (FAILED(MFCreateMemoryBuffer(DWORD(au.size()), &buf))) return false;
    BYTE* p = nullptr;
    buf->Lock(&p, nullptr, nullptr);
    std::memcpy(p, au.data(), au.size());
    buf->Unlock();
    buf->SetCurrentLength(DWORD(au.size()));
    ComPtr<IMFSample> s;
    MFCreateSample(&s);
    s->AddBuffer(buf.Get());
    s->SetSampleTime(t);
    HRESULT hr = mft->ProcessInput(0, s.Get(), 0);
    if (hr == MF_E_NOTACCEPTING) { Drain(frames); hr = mft->ProcessInput(0, s.Get(), 0); }
    if (FAILED(hr)) return false;
    Drain(frames);
    return true;
  }
  void Drain(std::vector<std::vector<uint8_t>>* frames) {
    for (;;) {
      MFT_OUTPUT_STREAM_INFO si{};
      mft->GetOutputStreamInfo(0, &si);
      MFT_OUTPUT_DATA_BUFFER ob{};
      ComPtr<IMFSample> os;
      if (!(si.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES))) {
        ComPtr<IMFMediaBuffer> ob_buf;
        MFCreateMemoryBuffer(si.cbSize ? si.cbSize : DWORD(stride * height * 3 / 2), &ob_buf);
        MFCreateSample(&os);
        os->AddBuffer(ob_buf.Get());
        ob.pSample = os.Get();
      }
      DWORD status = 0;
      HRESULT hr = mft->ProcessOutput(0, 1, &ob, &status);
      if (ob.pEvents) ob.pEvents->Release();
      if (hr == MF_E_TRANSFORM_STREAM_CHANGE) { if (!PickOutput()) return; continue; }
      if (FAILED(hr)) return;
      IMFSample* got = ob.pSample;
      ComPtr<IMFMediaBuffer> cb;
      if (got && SUCCEEDED(got->ConvertToContiguousBuffer(&cb))) {
        BYTE* p = nullptr;
        DWORD len = 0;
        if (SUCCEEDED(cb->Lock(&p, nullptr, &len))) {
          std::vector<uint8_t> y(size_t(size) * size);
          for (int r = 0; r < size && size_t(r) * stride + size <= len; r++)
            std::memcpy(&y[size_t(r) * size], p + size_t(r) * stride, size_t(size));
          cb->Unlock();
          frames->push_back(std::move(y));
        }
      }
      if (got && got != os.Get()) got->Release();
    }
  }
};

struct QualityResult {
  int size = 0;
  std::string error, decoder;
  int compared = 0;
  double psnr = NAN, psnr_dark = NAN, psnr_min = NAN;
};

// Encodes 2 seconds of one eye at full speed (no pacing), keeps the source luma of every 6th frame, decodes the whole
// stream again and compares. Dark: 16x16 blocks whose source luma is below 50 (limited range: about the darkest 15 %).
QualityResult MeasureQuality(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* world, int world_size, int size,
                      int bitrate_mbps) {
  QualityResult q;
  q.size = size;
  const int fps = 90, frames = 180, every = 6;
  Nv12Converter conv;
  MfEncoder enc;
  EncoderConfig ec;
  ec.width = ec.height = size;
  ec.fps = fps;
  ec.bitrate_kbps = bitrate_mbps * 1000 / 2;
  std::string err;
  if (!conv.Init(dev, ctx, world_size, world_size, DXGI_FORMAT_R8G8B8A8_UNORM, size, size, &err) ||
      !enc.Init(dev, ec, &err)) { q.error = err; return q; }
  Decoder dec;
  if (!dec.Init(size, &err)) { q.error = err; return q; }
  q.decoder = dec.name;
  D3D11_TEXTURE2D_DESC sd{};
  sd.Width = sd.Height = UINT(size);
  sd.MipLevels = sd.ArraySize = 1;
  sd.Format = DXGI_FORMAT_NV12;
  sd.SampleDesc.Count = 1;
  sd.Usage = D3D11_USAGE_STAGING;
  sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  ComPtr<ID3D11Texture2D> staging;
  if (FAILED(dev->CreateTexture2D(&sd, nullptr, &staging))) { q.error = "staging texture"; return q; }
  std::vector<std::vector<uint8_t>> refs;   // source luma of frames 0, every, 2 * every...
  std::vector<std::vector<uint8_t>> decoded;
  std::vector<uint8_t> out;
  for (int k = 0; k < frames; k++) {
    const RECT v = View(k * 2, size, world_size, 0, fps);   // twice the head speed of the timed runs: harder
    ID3D11Texture2D* nv12 = conv.Convert(world, &v);
    if (!nv12 || !enc.Encode(nv12, int64_t(k) * 10'000'000 / fps, k == 0, out)) { q.error = "encoding failed"; return q; }
    if (k % every == 0) {
      ctx->CopyResource(staging.Get(), nv12);
      D3D11_MAPPED_SUBRESOURCE m{};
      if (SUCCEEDED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
        std::vector<uint8_t> y(size_t(size) * size);
        for (int r = 0; r < size; r++)
          std::memcpy(&y[size_t(r) * size], static_cast<uint8_t*>(m.pData) + size_t(r) * m.RowPitch, size_t(size));
        ctx->Unmap(staging.Get(), 0);
        refs.push_back(std::move(y));
      }
    }
    if (!dec.Feed(out, int64_t(k) * 10'000'000 / fps, &decoded)) { q.error = "decoding failed"; return q; }
  }
  dec.mft->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
  dec.Drain(&decoded);
  double se = 0, se_dark = 0, n = 0, n_dark = 0, worst = INFINITY;
  for (size_t i = 0; i < refs.size(); i++) {
    const size_t f = i * every;
    if (f >= decoded.size()) break;
    const std::vector<uint8_t>& a = refs[i];
    const std::vector<uint8_t>& b = decoded[f];
    double fse = 0;
    for (int by = 0; by + 16 <= size; by += 16) {
      for (int bx = 0; bx + 16 <= size; bx += 16) {
        double bse = 0, mean = 0;
        for (int y = by; y < by + 16; y++) {
          for (int x = bx; x < bx + 16; x++) {
            const double d = double(a[size_t(y) * size + x]) - double(b[size_t(y) * size + x]);
            bse += d * d;
            mean += a[size_t(y) * size + x];
          }
        }
        fse += bse;
        if (mean / 256.0 < 50) { se_dark += bse; n_dark += 256; }
      }
    }
    const double fn = double(size / 16 * 16) * (size / 16 * 16);
    se += fse;
    n += fn;
    worst = std::min(worst, 10.0 * std::log10(255.0 * 255.0 / std::max(1e-9, fse / fn)));
    q.compared++;
  }
  if (q.compared) {
    q.psnr = 10.0 * std::log10(255.0 * 255.0 / std::max(1e-9, se / n));
    if (n_dark > 0) q.psnr_dark = 10.0 * std::log10(255.0 * 255.0 / std::max(1e-9, se_dark / n_dark));
    q.psnr_min = worst;
  } else {
    q.error = "the decoder gave no frames";
  }
  return q;
}

std::vector<int> ParseList(const char* s) {
  std::vector<int> v;
  for (const char* p = s; *p;) {
    v.push_back(std::atoi(p));
    while (*p && *p != ',') p++;
    if (*p) p++;
  }
  return v;
}

}  // namespace

int main(int argc, char** argv) {
  std::string out_path;
  std::vector<int> sizes = {1408, 1568, 1792, 2096, 2208};
  std::vector<int> rates = {72, 90, 120};
  int bitrate = 150;
  double seconds = 4.0;
  bool quality = true;
  for (int i = 1; i < argc; i++) {
    if (!std::strcmp(argv[i], "--out") && i + 1 < argc) out_path = argv[++i];
    else if (!std::strcmp(argv[i], "--sizes") && i + 1 < argc) sizes = ParseList(argv[++i]);
    else if (!std::strcmp(argv[i], "--fps") && i + 1 < argc) rates = ParseList(argv[++i]);
    else if (!std::strcmp(argv[i], "--bitrate") && i + 1 < argc) bitrate = std::atoi(argv[++i]);
    else if (!std::strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = std::atof(argv[++i]);
    else if (!std::strcmp(argv[i], "--no-quality")) quality = false;
  }
  std::sort(sizes.begin(), sizes.end());
  std::sort(rates.begin(), rates.end());
  const Clock::time_point start = Clock::now();
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
  timeBeginPeriod(1);

  // The adapter tested: the one with the most video memory (the gaming GPU on a laptop with two).
  const std::vector<Adapter> adapters = Adapters();
  int chosen = -1;
  for (size_t i = 0; i < adapters.size(); i++)
    if (adapters[i].desc.VendorId != 0x1414 &&
        (chosen < 0 || adapters[i].desc.DedicatedVideoMemory > adapters[size_t(chosen)].desc.DedicatedVideoMemory))
      chosen = int(i);
  std::string json = "{\"version\":1";
  json += ",\"system\":" + SystemJson(adapters, chosen);
  if (chosen < 0) {
    json += ",\"error\":\"no graphics adapter\"}";
  } else {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
    HRESULT hr = D3D11CreateDevice(adapters[size_t(chosen)].adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                   D3D11_CREATE_DEVICE_VIDEO_SUPPORT, &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (FAILED(hr)) {
      json += ",\"error\":" + Str("D3D11CreateDevice " + HrText(hr)) + "}";
    } else {
      ComPtr<ID3D10Multithread> mt;
      if (SUCCEEDED(ctx.As(&mt))) mt->SetMultithreadProtected(TRUE);
      const int total = 1 + int(sizes.size() * rates.size()) + (quality ? int(sizes.size()) : 0);
      int done = 0;
      Progress(done, total, "encoders");
      json += ",\"encoders\":" + CapabilitiesJson(adapters[size_t(chosen)].desc, dev.Get());
      Progress(++done, total, "picture");

      const int world_size = sizes.back() * 2;
      D3D11_TEXTURE2D_DESC td{};
      td.Width = td.Height = UINT(world_size);
      td.MipLevels = td.ArraySize = 1;
      td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      td.SampleDesc.Count = 1;
      td.Usage = D3D11_USAGE_DEFAULT;
      td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
      const std::vector<uint32_t> px = MakeWorld(world_size, world_size);
      D3D11_SUBRESOURCE_DATA init{px.data(), UINT(world_size * 4), 0};
      ComPtr<ID3D11Texture2D> world;
      dev->CreateTexture2D(&td, &init, &world);

      json += ",\"bitrateMbps\":" + std::to_string(bitrate) + ",\"runs\":[";
      bool first = true;
      for (int fps : rates) {
        bool failed = false;
        for (int size : sizes) {
          char step[48];
          std::snprintf(step, sizeof step, "encode %d px %d Hz", size, fps);
          RunResult r;
          r.size = size;
          r.fps = fps;
          if (failed) {
            r.error = "skipped (a smaller size already failed)";
          } else {
            Progress(done, total, step);
            r = TimedRun(dev.Get(), ctx.Get(), world.Get(), world_size, size, fps, bitrate, seconds);
            failed = !r.ok;
          }
          done++;
          json += std::string(first ? "" : ",") + "{\"size\":" + std::to_string(size) + ",\"fps\":" + std::to_string(fps) +
                  ",\"ok\":" + (r.ok ? "true" : "false");
          if (!r.error.empty()) json += ",\"error\":" + Str(r.error);
          else
            json += ",\"frames\":" + std::to_string(r.frames) + ",\"late\":" + std::to_string(r.late) +
                    ",\"dropped\":" + std::to_string(r.dropped) + ",\"avgMs\":" + Num(r.avg) + ",\"p50Ms\":" + Num(r.p50) +
                    ",\"p95Ms\":" + Num(r.p95) + ",\"p99Ms\":" + Num(r.p99) + ",\"maxMs\":" + Num(r.max) +
                    ",\"busyAvgMs\":" + Num(r.busy_avg) + ",\"busyP99Ms\":" + Num(r.busy_p99) + ",\"mbps\":" + Num(r.mbps, 1);
          json += "}";
          first = false;
        }
      }
      json += "]";
      if (quality) {
        json += ",\"quality\":[";
        for (size_t i = 0; i < sizes.size(); i++) {
          Progress(done, total, "quality " + std::to_string(sizes[i]) + " px");
          const QualityResult q = MeasureQuality(dev.Get(), ctx.Get(), world.Get(), world_size, sizes[i], bitrate);
          done++;
          json += std::string(i ? "," : "") + "{\"size\":" + std::to_string(q.size);
          if (!q.error.empty()) json += ",\"error\":" + Str(q.error);
          else
            json += ",\"decoder\":" + Str(q.decoder) + ",\"frames\":" + std::to_string(q.compared) +
                    ",\"psnr\":" + Num(q.psnr) + ",\"psnrDark\":" + Num(q.psnr_dark) + ",\"psnrWorstFrame\":" + Num(q.psnr_min);
          json += "}";
        }
        json += "]";
      }
      Progress(total, total, "done");
      json += ",\"seconds\":" + Num(std::chrono::duration<double>(Clock::now() - start).count(), 1) + "}";
    }
  }
  timeEndPeriod(1);
  if (out_path.empty()) {
    std::printf("%s\n", json.c_str());
  } else {
    FILE* f = std::fopen(out_path.c_str(), "wb");
    if (!f) { std::fprintf(stderr, "cannot write %s\n", out_path.c_str()); return 1; }
    std::fwrite(json.data(), 1, json.size(), f);
    std::fclose(f);
  }
  return 0;
}
