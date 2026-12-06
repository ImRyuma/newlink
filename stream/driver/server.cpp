#include "server.h"

#include "../src/encoder_d3d12.h"
#include "../src/encoder_nvenc.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <dxgi1_6.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>

#include <d3dcompiler.h>


using Microsoft::WRL::ComPtr;

namespace newlink {
namespace {

int64_t NowMs() { return int64_t(GetTickCount64()); }

// Text for a JSON string: quotes and backslashes escaped, control characters dropped, at most 300 characters.
std::string JsonText(const std::string& in) {
  std::string out;
  for (char ch : in.substr(0, 300)) {
    if (ch == '"' || ch == '\\') out += '\\';
    if (static_cast<unsigned char>(ch) >= 0x20) out += ch;
  }
  return out;
}
// Millisecond clock precise enough for RateController's 50 ms windows (GetTickCount64 moves by 16 ms).
int64_t SteadyMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

DXGI_FORMAT TypedFormat(DXGI_FORMAT f) {
  switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8X8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default: return f;
  }
}

void QuatRotate(const float q[4], const float v[3], float out[3]) {
  // out = q * v * q^-1 (q is x y z w)
  float tx = 2 * (q[1] * v[2] - q[2] * v[1]), ty = 2 * (q[2] * v[0] - q[0] * v[2]), tz = 2 * (q[0] * v[1] - q[1] * v[0]);
  out[0] = v[0] + q[3] * tx + (q[1] * tz - q[2] * ty);
  out[1] = v[1] + q[3] * ty + (q[2] * tx - q[0] * tz);
  out[2] = v[2] + q[3] * tz + (q[0] * ty - q[1] * tx);
}

// Hand tuning of the controller pose, read from %LOCALAPPDATA%/NewLink/controller-offset.txt once a second:
// "x y z pitch" in centimetres and degrees, in the controller's own frame (x right on the right hand and mirrored on
// the left, y up, z backwards; pitch about x, positive tilts the tip up). Lets the offset be tuned while watching.
struct HandTuning { float x = 0, y = 0, z = 0, pitch = 0; };

HandTuning LoadTuning() {
  static HandTuning cached;
  static int64_t read_ms = 0;
  if (NowMs() - read_ms < 1000) return cached;
  read_ms = NowMs();
  HandTuning h;
  char path[MAX_PATH];
  DWORD n = GetEnvironmentVariableA("LOCALAPPDATA", path, MAX_PATH);
  if (n && n < MAX_PATH - 40) {
    std::strcat(path, "/NewLink/controller-offset.txt");
    if (FILE* f = std::fopen(path, "r")) {
      if (std::fscanf(f, "%f %f %f %f", &h.x, &h.y, &h.z, &h.pitch) != 4) h = HandTuning{};
      std::fclose(f);
    }
  }
  cached = h;
  return h;
}

void QuatMul(const float a[4], const float b[4], float out[4]) {
  out[0] = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
  out[1] = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
  out[2] = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
  out[3] = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
}

void AxisQuat(int axis, float deg, float out[4]) {
  float h = deg * 3.14159265f / 180.0f / 2.0f;
  out[0] = out[1] = out[2] = 0;
  out[axis] = std::sin(h);
  out[3] = std::cos(h);
}

// pose = pose * (q_off, p_off), p_off in the pose's own frame; the linear velocity gains w x (offset in the world).
void ApplyLocal(TrackedPose& t, const float q_off[4], const float p_off[3]) {
  float off[3];
  QuatRotate(t.q, p_off, off);
  for (int i = 0; i < 3; i++) t.p[i] += off[i];
  const float* w = t.ang_vel;
  t.lin_vel[0] += w[1] * off[2] - w[2] * off[1];
  t.lin_vel[1] += w[2] * off[0] - w[0] * off[2];
  t.lin_vel[2] += w[0] * off[1] - w[1] * off[0];
  const float a[4] = {t.q[0], t.q[1], t.q[2], t.q[3]};
  QuatMul(a, q_off, t.q);
}

// The headset app sends the OpenXR grip pose of each controller; SteamVR wants the pose its controller render models
// (Quest 2 Touch, PICO 4) are drawn from. The conversion follows ALVR, which streams PICO 4 controllers the same way:
// its client moves the PICO grip pose by (-1, -3.5, 0) cm turned 6 degrees about y then -6 degrees about x
// (alvr/client_openxr/src/interaction.rs), and its server moves that by its default controller offset, 11 cm back
// along z (alvr/session/src/settings.rs). Right hand mirrored. The render models' own "openxr_grip" component gave the
// same position but a 20.6 degree tilt, and the controllers then drifted from the hands as they turned.
void GripToTouchPose(TrackedPose& t, int side) {
  if (!t.valid) return;
  const float mirror = side == 0 ? 1.0f : -1.0f;
  float ry[4], rx[4], q[4];
  AxisQuat(1, 6.0f * mirror, ry);
  AxisQuat(0, -6.0f, rx);
  QuatMul(ry, rx, q);
  const float back[3] = {0, 0, -0.11f};
  float b[3];
  QuatRotate(q, back, b);
  const float p[3] = {-0.01f * mirror + b[0], -0.035f + b[1], b[2]};
  ApplyLocal(t, q, p);
  // Hand tuning on top, in the device's own frame.
  const HandTuning tune = LoadTuning();
  if (tune.x || tune.y || tune.z || tune.pitch) {
    const float local[3] = {-mirror * tune.x / 100.0f, tune.y / 100.0f, tune.z / 100.0f};
    float r[4];
    AxisQuat(0, tune.pitch, r);
    const float none[4] = {0, 0, 0, 1};
    ApplyLocal(t, none, local);
    const float zero[3] = {0, 0, 0};
    ApplyLocal(t, r, zero);
  }
}

}  // namespace

StreamServer::StreamServer(ServerSettings s, LogFn log) : s_(std::move(s)), log_(std::move(log)) {
  hand_smoothing_pct_ = s_.hand_smoothing_pct;
  fovea_on_ = s_.fovea_gaze;
  rate_.Reset(s_.bitrate_kbps, SteadyMs());
  rate_.set_enabled(s_.adaptive_bitrate);
  rate_kbps_ = rate_.kbps();
  separate_ring_ = s_.separate_ring;
  WSADATA w;
  WSAStartup(MAKEWORD(2, 2), &w);
}

StreamServer::~StreamServer() { Stop(); }

namespace {

// The GPU preference the user set for this program in Windows (Settings > System > Display > Graphics), kept in
// HKCU\Software\Microsoft\DirectX\UserGpuPreferences under the program's path as "GpuPreference=N;": 1 power saving,
// 2 high performance. Unspecified when there is none.
DXGI_GPU_PREFERENCE UserGpuPreference() {
  wchar_t exe[MAX_PATH];
  const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
  if (n == 0 || n >= MAX_PATH) return DXGI_GPU_PREFERENCE_UNSPECIFIED;
  wchar_t v[128] = {};
  DWORD size = sizeof v;
  if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\DirectX\\UserGpuPreferences", exe, RRF_RT_REG_SZ, nullptr, v,
                   &size) != ERROR_SUCCESS)
    return DXGI_GPU_PREFERENCE_UNSPECIFIED;
  const wchar_t* p = std::wcsstr(v, L"GpuPreference=");
  if (!p) return DXGI_GPU_PREFERENCE_UNSPECIFIED;
  const int pref = _wtoi(p + 14);
  return pref == 1 ? DXGI_GPU_PREFERENCE_MINIMUM_POWER
         : pref == 2 ? DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE : DXGI_GPU_PREFERENCE_UNSPECIFIED;
}

std::string AdapterName(IDXGIAdapter1* a) {
  DXGI_ADAPTER_DESC1 d;
  if (!a || FAILED(a->GetDesc1(&d))) return "?";
  char name[128];
  WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, name, sizeof name, nullptr, nullptr);
  return name;
}

}  // namespace

bool StreamServer::InitGpu(std::string* err) {
  // SteamVR's compositor renders into textures this driver makes on its device (Hmd::CreateSwapTextureSet) and is
  // sent to that GPU (Prop_GraphicsAdapterLuid_Uint64), so this is the GPU that runs VR and encodes. The order: the
  // preference set for vrserver.exe in Windows' graphics settings if any, else the high-performance GPU (the discrete
  // one on a laptop with two GPUs); on Windows without that API, the adapter with the most dedicated memory. Software
  // adapters and GPUs that cannot make a video device (D3D11 video support, needed by the colour converter and the
  // encoder) are skipped.
  ComPtr<IDXGIFactory1> f;
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) { *err = "CreateDXGIFactory1 failed"; return false; }
  std::vector<ComPtr<IDXGIAdapter1>> order;
  ComPtr<IDXGIFactory6> f6;
  const DXGI_GPU_PREFERENCE user = UserGpuPreference();
  if (SUCCEEDED(f.As(&f6))) {
    const DXGI_GPU_PREFERENCE pref = user != DXGI_GPU_PREFERENCE_UNSPECIFIED ? user : DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE;
    ComPtr<IDXGIAdapter1> a;
    for (UINT i = 0; SUCCEEDED(f6->EnumAdapterByGpuPreference(i, pref, IID_PPV_ARGS(&a))); i++, a.Reset()) order.push_back(a);
  } else {
    ComPtr<IDXGIAdapter1> a;
    for (UINT i = 0; f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; i++, a.Reset()) order.push_back(a);
    std::stable_sort(order.begin(), order.end(), [](const ComPtr<IDXGIAdapter1>& x, const ComPtr<IDXGIAdapter1>& y) {
      DXGI_ADAPTER_DESC1 dx{}, dy{};
      x->GetDesc1(&dx);
      y->GetDesc1(&dy);
      return dx.DedicatedVideoMemory > dy.DedicatedVideoMemory;
    });
  }
  std::string skipped;
  for (const ComPtr<IDXGIAdapter1>& a : order) {
    DXGI_ADAPTER_DESC1 d;
    if (FAILED(a->GetDesc1(&d)) || (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) continue;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
    const UINT flags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    const HRESULT hr = D3D11CreateDevice(a.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, &fl, 1, D3D11_SDK_VERSION,
                                         &device_, nullptr, &ctx_);
    if (FAILED(hr)) {
      char b[32];
      std::snprintf(b, sizeof b, " (0x%08lX)", static_cast<unsigned long>(hr));
      skipped += (skipped.empty() ? "" : ", ") + AdapterName(a.Get()) + b;
      continue;
    }
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(ctx_.As(&mt))) mt->SetMultithreadProtected(TRUE);
    // NewLink's own passes (layers, sharpening, edge warp, colour conversion) are short but sit between the game's
    // frame and the encoder: ahead of the game's work in the GPU's queue, they no longer wait for it when the game
    // keeps the GPU busy (SteamVR's compositor asks the same for itself).
    ComPtr<IDXGIDevice> dxgi;
    const bool raised = s_.gpu_priority == 0 || (SUCCEEDED(device_.As(&dxgi)) && SUCCEEDED(dxgi->SetGPUThreadPriority(s_.gpu_priority)));
    {
      std::lock_guard<std::mutex> l(live_mu_);
      gpu_name_ = AdapterName(a.Get());
    }
    Log("GPU: " + AdapterName(a.Get()) + (raised ? "" : " (GPU priority refused)") +
        (user == DXGI_GPU_PREFERENCE_UNSPECIFIED ? "" : " (Windows graphics setting of vrserver.exe)") +
        (skipped.empty() ? "" : "; skipped " + skipped));
    return true;
  }
  *err = order.empty() ? std::string("no GPU found") : "no GPU could make a D3D11 video device: " + skipped;
  return false;
}

// Checks once, before any headset connects, that the GPU can encode what the settings ask for, so a problem shows at
// SteamVR's start (log and driver-live.json) instead of as a black picture. HEVC falls back to H.264 when the GPU has
// no HEVC encoder (older GPUs) or its encoder refuses the size; the headset follows the codec of the stream
// configuration it is sent.
void StreamServer::CheckEncoder() {
  if (!device_) { SetEncoderStatus("", "no GPU"); return; }
  EncoderConfig ec;
  ec.width = ec.height = s_.EncodeSize();
  ec.fps = s_.fps;
  ec.bitrate_kbps = s_.bitrate_kbps;
  ec.hevc = s_.hevc;
  ec.min_qp = s_.min_qp;
  ec.ten_bit = s_.hevc && s_.ten_bit;
  ec.zone_qp = s_.zone_qp;
  ec.edge_qp = s_.edge_qp;
  ec.nvenc_preset = s_.nvenc_preset;
  std::string err, note;
  auto probe = CreateEncoder(ec, &err, &note);
  if (!note.empty()) Log("encoder: " + note + ", Media Foundation is used instead");
  if (probe) { SetEncoderStatus(probe->name(), ""); return; }
  Log("encoder check failed: " + err);
  // Main10 is optional: an encoder without it (older GPUs, some AMD and Intel drivers) streams 8-bit HEVC.
  if (ec.ten_bit) {
    ec.ten_bit = false;
    s_.ten_bit = false;
    std::string err8;
    probe = CreateEncoder(ec, &err8, &note);
    if (probe) {
      Log("encoder: 10-bit HEVC is not available, 8-bit is used instead (" + probe->name() + ")");
      SetEncoderStatus(probe->name(), "");
      return;
    }
    Log("encoder check failed: " + err8);
  }
  if (s_.hevc) {
    ec.hevc = false;
    std::string err2;
    probe = CreateEncoder(ec, &err2, &note);
    if (probe) {
      Log("encoder: HEVC is not available, H.264 is used instead (" + probe->name() + ")");
      s_.hevc = false;
      SetEncoderStatus(probe->name(), "");
      return;
    }
    Log("encoder check failed: " + err2);
  }
  SetEncoderStatus("", err);
}

std::unique_ptr<VideoEncoder> StreamServer::CreateEncoder(const EncoderConfig& ec, std::string* err, std::string* note) {
  note->clear();
  const std::string& api = s_.encoder_api;
  std::string why;
  if (api == "nvenc" || (api == "auto" && NvencEncoder::IsNvidia(device_.Get()))) {
    auto nv = std::make_unique<NvencEncoder>();
    if (nv->Init(device_.Get(), ec, &why)) return nv;
    *note = "NVENC failed (" + why + ")";
  } else if (api == "d3d12") {
    auto d = std::make_unique<D3d12Encoder>();
    if (!ec.hevc) *note = "D3D12 video encoding is HEVC only";
    else if (d->Init(device_.Get(), ec, &why)) return d;
    else *note = "D3D12 video encoding failed (" + why + ")";
  } else if (api != "auto" && api != "mf") {
    *note = "unknown encoderApi \"" + api + "\"";
  }
  auto mf = std::make_unique<MfEncoder>();
  if (mf->Init(device_.Get(), ec, err)) return mf;
  return nullptr;
}

void StreamServer::SetEncoderStatus(const std::string& name, const std::string& error) {
  std::lock_guard<std::mutex> l(live_mu_);
  encoder_name_ = name;
  encoder_error_ = error;
}

void StreamServer::Start() {
  if (running_) return;
  std::string err;
  if (!device_ && !InitGpu(&err)) Log("GPU init failed: " + err);
  CheckEncoder();   // before the threads that read s_.hevc start
  running_ = true;
  frame_period_ns_ = 1'000'000'000LL / (s_.fps > 0 ? s_.fps : 90);
  headset_volume_ = s_.headset_volume_pct;
  mic_volume_ = s_.mic_volume_pct;
  mic_enabled_ = s_.mic_enabled;
  for (int e = 0; e < 2; e++) eye_[e].worker = std::thread([this, e] { EncoderThread(e); });
  // Apps get the headset microphone through a virtual audio cable: the one the user picked, or the first found.
  mic_name_ = s_.mic_device == "off" ? "" : s_.mic_device.empty() ? FindVirtualCable() : s_.mic_device;
  if (s_.mic_device.empty())
    Log(mic_name_.empty() ? "microphone: no virtual audio cable found (install VB-Audio Virtual Cable to use the "
                            "headset microphone)"
                          : "microphone: virtual audio cable found: " + mic_name_);
  // NewLink headset app: its own discovery, connection and reconnection (NewLinkLink).
  app_ = std::make_unique<NewLinkLink>(s_.headset_host, uint16_t(0));
  if (s_.headset_address) app_->on_host(s_.headset_address);
  app_->on_log([this](const std::string& m) { Log("app link: " + m); });
  app_->on_message([this](uint8_t t, const uint8_t* d, size_t n) { OnAppMessage(t, d, n); });
  app_->on_connection([this](bool up) { if (!up) { app_ready_ = false; headset_audio_settings_ = false; } });
  app_->Start();
  stop_flag_thread_ = std::thread([this] { StopFlagLoop(); });
  // Started even when off: the audio tab can switch it on while SteamVR runs (ApplyLive).
  audio_on_ = s_.audio_device != "off";
  audio_out_.Start(s_.audio_device, [this](const int16_t* pcm, size_t frames) {
    if (!audio_on_ || !streaming()) return;
    std::vector<uint8_t> m(sizeof(nlp::AudioHeader) + frames * 4);
    nlp::AudioHeader h{audio_seq_++, 2, uint16_t(frames)};
    std::memcpy(m.data(), &h, sizeof h);
    ScaleVolume(pcm, reinterpret_cast<int16_t*>(m.data() + sizeof h), frames * 2, headset_audio_settings_ ? 100 : headset_volume_.load());
    app_->Send(nlp::kAudio, m.data(), m.size());
  }, log_, [](const std::vector<std::string>& names) { WriteAudioSources(names); });
  if (!mic_name_.empty()) mic_.Start(mic_name_, log_);
  Log("headset: NewLink app");
}

void StreamServer::Stop() {
  if (!running_) return;
  running_ = false;
  // SteamVR gives drivers 10 s to shut down, then aborts and may start next time without them: each step that takes
  // long is logged, to find what holds the shutdown.
  int64_t t = SteadyMs();
  auto step = [&](const char* what) {
    const int64_t now = SteadyMs();
    Log("shutdown: " + std::string(what) + " stopped in " + std::to_string(now - t) + " ms");
    t = now;
  };
  if (stop_flag_thread_.joinable()) stop_flag_thread_.join();
  step("stop flag watcher");
  if (app_) app_->Stop();
  step("headset app link");
  for (auto& e : eye_) { { std::lock_guard<std::mutex> l(e.mu); e.has_job = false; } e.cv.notify_all(); }
  for (auto& e : eye_) if (e.worker.joinable()) e.worker.join();
  step("encoders");
  audio_out_.Stop();
  WriteAudioSources({});
  step("PC sound capture");
  mic_.Stop();
  step("microphone");
  if (face_socket_ != uintptr_t(INVALID_SOCKET)) closesocket(SOCKET(face_socket_));
  face_socket_ = uintptr_t(INVALID_SOCKET);
}

std::string StreamServer::StopFlagPath() {
  char dir[MAX_PATH] = "";
  DWORD n = GetEnvironmentVariableA("LOCALAPPDATA", dir, MAX_PATH);
  return n && n < MAX_PATH ? std::string(dir) + "\\NewLink\\stream-stopped" : std::string();
}

void StreamServer::SendAudioSettings() {
  const nlp::AudioSettings a{uint32_t(headset_volume_.load()), mic_enabled_ ? 1u : 0u, 0u};
  if (app_ && app_->Send(nlp::kAudioSettings, &a, sizeof a))
    Log("audio settings to the headset: volume " + std::to_string(a.volume) + "%, microphone " + (a.mic ? "on" : "muted"));
}

// The volume and microphone chosen in the headset menu, for NewLink's audio tab ("volume=..", "mic=.." lines).
void StreamServer::WriteHeadsetAudio(int volume, bool mic) {
  const std::string stop = StopFlagPath();
  if (stop.empty()) return;
  const std::string path = stop.substr(0, stop.size() - std::strlen("stream-stopped")) + "headset-audio.txt";
  if (FILE* f = std::fopen((path + ".tmp").c_str(), "wb")) {
    std::fprintf(f, "volume=%d\nmic=%d\n", volume, mic ? 1 : 0);
    std::fclose(f);
    MoveFileExA((path + ".tmp").c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
  }
}

// The outputs the headset sound comes from, one per line, for NewLink's audio tab; empty while none is captured.
void StreamServer::WriteAudioSources(const std::vector<std::string>& names) {
  const std::string stop = StopFlagPath();
  if (stop.empty()) return;
  const std::string path = stop.substr(0, stop.size() - std::strlen("stream-stopped")) + "audio-sources.txt";
  if (FILE* f = std::fopen(path.c_str(), "wb")) {
    for (const std::string& n : names) std::fprintf(f, "%s\n", n.c_str());
    std::fclose(f);
  }
}

void StreamServer::WriteDriverLive(double secs) {
  const std::string stop = StopFlagPath();
  if (stop.empty() || secs <= 0) return;
  LiveCounts c;
  std::string gpu, encoder, error;
  {
    std::lock_guard<std::mutex> l(live_mu_);
    c = live_;
    live_ = LiveCounts{};
    gpu = JsonText(gpu_name_);
    encoder = JsonText(encoder_name_);
    error = JsonText(encoder_error_);
  }
  const int waited = live_waited_.exchange(0), busy = live_busy_skips_.exchange(0), net = live_rate_skips_.exchange(0);
  float queue_ms;
  {
    std::lock_guard<std::mutex> rl(rate_mu_);
    queue_ms = rate_.standing_ms();
  }
  const int target = rate_kbps_.load() > 0 ? rate_kbps_.load() : s_.bitrate_kbps;   // per eye
  char b[1536];
  std::snprintf(b, sizeof b,
                "{\"streaming\":%d,\"presented_fps\":%.1f,\"encoded_fps\":%.1f,\"encode_ms_avg\":%.2f,\"encode_ms_max\":%.2f,"
                "\"frame_kb\":%.1f,\"sent_kbps\":%.0f,\"target_kbps\":%d,\"waited\":%d,\"skipped_busy\":%d,"
                "\"skipped_network\":%d,\"queue_ms\":%.1f,\"rtt_ms\":%.2f,\"render_px\":%d,\"encode_px\":%d,\"fps\":%d,"
                "\"codec\":\"%s\",\"foveated\":%d,\"gpu\":\"%s\",\"encoder\":\"%s\",\"error\":\"%s\"}\n",
                streaming() ? 1 : 0, c.presented / secs, c.encoded / secs, c.encoded ? c.enc_ms_sum / c.encoded : 0.0,
                c.enc_ms_max, c.encoded ? c.bytes / 1024.0 / c.encoded : 0.0,
                c.bytes * 8.0 * 2 / 1000.0 / secs,   // both eyes, from the left one's
                target * 2, waited / 2, busy, net, queue_ms, rate_rtt_us_ / 1000.0, s_.eye_size, s_.EncodeSize(), s_.fps,
                s_.hevc ? "hevc" : "h264", s_.fovea_gaze && s_.Warp().on && fovea_on_ ? 1 : 0, gpu.c_str(), encoder.c_str(),
                error.c_str());
  // Written aside and moved over it, so a reader never gets half a file.
  const std::string dir = stop.substr(0, stop.size() - std::strlen("stream-stopped"));
  const std::string tmp = dir + "driver-live.tmp", path = dir + "driver-live.json";
  if (FILE* f = std::fopen(tmp.c_str(), "wb")) {
    const bool ok = std::fputs(b, f) >= 0;
    if (std::fclose(f) == 0 && ok) MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
  }
}

std::string StreamServer::LiveSettingsPath() {
  const std::string stop = StopFlagPath();
  return stop.empty() ? stop : stop.substr(0, stop.size() - std::strlen("stream-stopped")) + "stream-live.txt";
}

namespace {
// Whole content of a small file, shared with its writer; "" if it cannot be read (*error: GetLastError()).
std::string ReadSmallFile(const std::string& path, DWORD* error = nullptr) {
  std::string text;
  HANDLE h = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    if (error) *error = GetLastError();
    return text;
  }
  char buf[4096];
  DWORD n = 0;
  if (ReadFile(h, buf, sizeof buf, &n, nullptr)) text.assign(buf, n);
  CloseHandle(h);
  if (error) *error = 0;
  return text;
}

// Value of a "key=value" line of LiveSettingsPath(); "" when the key is missing.
std::string LiveValue(const std::string& text, const char* key) {
  const std::string k = "\n" + std::string(key) + "=", t = "\n" + text;
  const size_t at = t.find(k);
  if (at == std::string::npos) return "";
  const size_t from = at + k.size(), end = t.find_first_of("\r\n", from);
  return t.substr(from, end == std::string::npos ? std::string::npos : end - from);
}
}  // namespace

void StreamServer::PushMic(const int16_t* pcm, size_t frames) {
  const int v = mic_enabled_ ? mic_volume_.load() : 0;   // muted in the app or the headset menu: silence
  if (v == 100) { mic_.Push(pcm, frames); return; }
  std::vector<int16_t> scaled(frames * 2);
  ScaleVolume(pcm, scaled.data(), scaled.size(), v);
  mic_.Push(scaled.data(), frames);
}

void StreamServer::ApplyLive(const std::string& text) {
  bool config = false;
  const std::string hv = LiveValue(text, "headsetVolume"), mv = LiveValue(text, "micVolume");
  bool audio_changed = false;
  if (!hv.empty() && std::clamp(std::atoi(hv.c_str()), 0, 100) != headset_volume_) {
    headset_volume_ = std::clamp(std::atoi(hv.c_str()), 0, 100);
    audio_changed = true;
    Log("live settings: headset volume " + std::to_string(headset_volume_) + "%");
  }
  const std::string me = LiveValue(text, "micEnabled");
  if (!me.empty() && (me != "0") != mic_enabled_) {
    mic_enabled_ = me != "0";
    audio_changed = true;
    Log(std::string("live settings: microphone ") + (mic_enabled_ ? "on" : "muted"));
  }
  if (!mv.empty() && std::atoi(mv.c_str()) != mic_volume_) {
    mic_volume_ = std::clamp(std::atoi(mv.c_str()), 0, 200);
    Log("live settings: microphone volume " + std::to_string(mic_volume_) + "%");
  }
  // The app writes back what the headset menu just changed, a moment late: while the user is still moving the menu's
  // slider, that older value must not go back and move it.
  if (audio_changed && headset_audio_settings_ && NowMs() - menu_audio_ms_ > kMenuAudioQuietMs) SendAudioSettings();
  // Sound source picked in the audio tab: "auto", "off", or output names separated by '|'.
  const std::string src = LiveValue(text, "audioSource");
  if (!src.empty()) {
    const std::string dev = src == "auto" ? "" : src;
    if (dev != s_.audio_device) {
      if ((dev == "off") != (s_.audio_device == "off")) config = true;  // the headset starts or stops its player
      s_.audio_device = dev;
      audio_on_ = dev != "off";
      audio_out_.SetSource(dev);
      Log("live settings: sound source " + src);
    }
  }
  // Hand smoothing strength (percent).
  const std::string hsm = LiveValue(text, "handSmoothing");
  if (!hsm.empty() && std::atoi(hsm.c_str()) != hand_smoothing_pct_) {
    hand_smoothing_pct_ = std::clamp(std::atoi(hsm.c_str()), 0, 100);
    Log("live settings: hand smoothing " + std::to_string(hand_smoothing_pct_) + "%");
  }
  const std::string ab = LiveValue(text, "adaptiveBitrate");
  if (!ab.empty()) {
    std::lock_guard<std::mutex> l(rate_mu_);
    if ((ab != "0") != rate_.enabled()) {
      rate_.set_enabled(ab != "0");
      rate_kbps_ = rate_.kbps();
      rate_skip_ = false;
      Log(std::string("live settings: adaptive bitrate ") + (rate_.enabled() ? "on" : "off"));
    }
  }
  // The most the stream may use (per eye; the adaptive bitrate starts again from it), applied by the encoders' next frame.
  const int kbps = std::atoi(LiveValue(text, "bitrateKbps").c_str());
  if (kbps > 0 && kbps != s_.bitrate_kbps) {
    {
      std::lock_guard<std::mutex> l(rate_mu_);
      s_.bitrate_kbps = kbps;
      const bool on = rate_.enabled();
      rate_.Reset(kbps, SteadyMs());
      rate_.set_enabled(on);
      rate_kbps_ = rate_.kbps();
      rate_skip_ = false;
    }
    Log("live settings: bitrate " + std::to_string(kbps) + " kb/s per eye");
    config = true;   // StreamConfig.bitrate_kbps
  }
  // Encoded size and edge compression (the presets, the sharp zone): the pipelines are rebuilt between two frames.
  const std::string es = LiveValue(text, "encodeSize");
  if (!es.empty()) {
    const int size = std::max(0, std::atoi(es.c_str())) / 16 * 16;
    const std::string we = LiveValue(text, "warpEdgePercent");
    std::lock_guard<std::mutex> g(gpu_mu_);
    const int edge = we.empty() ? (resize_pending_ ? pending_warp_edge_pct_ : s_.warp_edge_pct) : std::clamp(std::atoi(we.c_str()), 0, 100);
    const int cur_size = resize_pending_ ? pending_encode_size_ : s_.encode_size;
    const int cur_edge = resize_pending_ ? pending_warp_edge_pct_ : s_.warp_edge_pct;
    if (size != cur_size || edge != cur_edge) {
      pending_encode_size_ = size;
      pending_warp_edge_pct_ = edge;
      resize_pending_ = true;
      Log("live settings: encoded size " + (size > 0 && size < s_.eye_size ? std::to_string(size) + " px, borders at " + std::to_string(edge) + "%"
                                                                          : std::string("full")) + " (next frame)");
    }
  }
  const std::string fg = LiveValue(text, "foveaGaze");
  if (!fg.empty() && (fg != "0") != fovea_on_) {
    fovea_on_ = fg != "0";
    const uint32_t tracking = fovea_on_ && s_.Warp().on ? (s_.tracking | nlp::kTrackGaze) : (s_.tracking & ~nlp::kTrackGaze);
    Log(std::string("live settings: foveated encoding follows the eyes ") + (fovea_on_ ? "on" : "off"));
    if (tracking != s_.tracking) {
      s_.tracking = tracking;
      if (app_ready_ && app_) app_->Send(nlp::kTrackingRequest, &tracking, sizeof tracking);
    }
  }
  const std::string sr = LiveValue(text, "handSeparateRing");
  if (!sr.empty() && (sr != "0") != separate_ring_) {
    separate_ring_ = sr != "0";
    Log(std::string("live settings: ring finger apart from the little finger ") + (separate_ring_ ? "on" : "off"));
  }
  // Hand tracking switched on or off in NewLink: the headset starts or stops sending the hands.
  const std::string ht = LiveValue(text, "handTracking");
  if (!ht.empty()) {
    const bool on = ht != "0";
    const uint32_t tracking = on ? (s_.tracking | nlp::kTrackHands) : (s_.tracking & ~nlp::kTrackHands);
    if (tracking != s_.tracking) {
      s_.tracking = tracking;
      s_.hand_tracking = on;
      Log(std::string("live settings: hand tracking ") + (on ? "on" : "off"));
      if (app_ready_ && app_) app_->Send(nlp::kTrackingRequest, &tracking, sizeof tracking);
    }
  }
  // Face tracking switched on or off in NewLink: the headset starts or stops reading and sending the face.
  const std::string fs = LiveValue(text, "faceSend");
  if (!fs.empty()) {
    const uint32_t face = fs != "0" ? s_.face_flags : 0u;
    const uint32_t tracking = (s_.tracking & ~(nlp::kTrackFace | nlp::kTrackEyes)) | face;
    if (tracking != s_.tracking) {
      s_.tracking = tracking;
      Log(std::string("live settings: face tracking ") + (face ? "on" : "off"));
      if (app_ready_ && app_) app_->Send(nlp::kTrackingRequest, &tracking, sizeof tracking);
    }
  }
  const std::string ns = LiveValue(text, "micNoiseSuppression");
  if (!ns.empty() && (ns != "0") != s_.mic_noise_suppression) {
    s_.mic_noise_suppression = ns != "0";
    config = true;
  }
  const std::string mode = LiveValue(text, "colorMode");
  if (!mode.empty()) {
    const uint32_t m = mode == "rec2020" ? nlp::kColorVivid : mode == "hsv1_4" ? nlp::kColorSaturated : nlp::kColorNatural;
    if (m != s_.color_mode) { s_.color_mode = m; config = true; }
  }
  const std::string srv = LiveValue(text, "superResolution");
  if (!srv.empty() && SuperResolutionOf(srv) != s_.super_resolution) {
    s_.super_resolution = SuperResolutionOf(srv);
    Log("live settings: headset super resolution " + srv);
    config = true;
  }
  const int sat = std::atoi(LiveValue(text, "saturationPercent").c_str());
  if (sat > 0 && sat != s_.saturation_pct) { s_.saturation_pct = sat; config = true; }
  const std::string sharp = LiveValue(text, "sharpenPercent");
  const int pct = std::atoi(sharp.c_str());
  if (!sharp.empty() && pct != s_.sharpen_pct) {
    // The pipeline always has the sharpened copy (EnsureEyePipeline): on, off and the strength apply at once.
    std::lock_guard<std::mutex> g(gpu_mu_);
    s_.sharpen_pct = pct;
    Log("live settings: " + (PcSharpen() ? "sharpened " + std::to_string(SharpenPct()) + "% before encoding"
                                         : std::string("no sharpening before encoding")));
    config = true;   // the headset's own sharpening follows (StreamConfig.sharpen)
  }
  if (config) {
    Log("live settings: colour mode " + (mode.empty() ? std::string("unchanged") : mode) + ", saturation " +
        std::to_string(s_.saturation_pct) + "%");
    if (app_ready_) SendStreamConfig();
  }
}

void StreamServer::StopFlagLoop() {
  const std::string path = StopFlagPath(), live_path = LiveSettingsPath();
  if (path.empty()) return;
  bool stopped = false;
  // What the file says when SteamVR starts is already in the settings SteamVR gave the driver: only changes count.
  DWORD err = 0, last_err = 0;
  std::string live = ReadSmallFile(live_path, &last_err);
  int64_t live_written_ms = NowMs();
  while (running_) {
    if (NowMs() - live_written_ms >= 1000) {
      WriteDriverLive((NowMs() - live_written_ms) / 1000.0);
      live_written_ms = NowMs();
    }
    const std::string now = ReadSmallFile(live_path, &err);
    // Not there (2) until NewLink first writes it; any other error is reported once.
    if (err != last_err) {
      last_err = err;
      if (err && err != ERROR_FILE_NOT_FOUND) Log("live settings: cannot read the file (error " + std::to_string(err) + ")");
    }
    // An empty read is the file being rewritten: the next read has its new content.
    if (!now.empty() && now != live) {
      live = now;
      ApplyLive(now);
    }
    const bool want = GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES;
    if (want != stopped) {
      stopped = want;
      if (stopped) {
        Log("stream stopped: NewLink was closed with \"close everything\" (it resumes when NewLink starts again)");
        app_->Stop();
        app_ready_ = false;
      } else {
        Log("stream resumed: NewLink started again");
        app_->Start();
      }
    }
    for (int i = 0; i < 5 && running_; i++) Sleep(100);
  }
}

bool StreamServer::streaming() const {
  return app_ && app_->connected() && app_ready_;
}

TrackedPose StreamServer::head() const { std::lock_guard<std::mutex> l(track_mu_); return head_; }
TrackedPose StreamServer::controller_pose(int side) const { std::lock_guard<std::mutex> l(track_mu_); return ctrl_[side & 1]; }

TrackedPose StreamServer::body_joint(int j) const {
  std::lock_guard<std::mutex> l(track_mu_);
  if (j < 0 || j >= int(body_.size())) return {};
  // Half a second without body data (trackers asleep, stream paused): the trackers show as not tracking.
  const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::steady_clock::now().time_since_epoch()).count();
  if (now - body_received_ns_ > 500'000'000) return {};
  return body_[size_t(j)];
}

// One face sample to VRCFaceTracking, in PICO's face packet layout (see ServerSettings::face_port). NewLink's own
// fields go in the packet's reserved area, which PICO leaves at zero (vrcft/NewLinkModule.cs, FaceReceiver):
//   offset 380: u32 magic "NLFE", u32 FaceSource, u32 Face flags, 6 floats Face::eye_dir.
// With the source kFaceFb, the weights are Meta's (XrFaceExpression2FB order), which only NewLink's module reads.
void StreamServer::SendFace(const uint8_t* d, size_t n) {
  if (n < nlp::kFaceSizeV1) return;
  nlp::Face f{};
  std::memcpy(&f, d, std::min(n, sizeof f));
  if (!(f.flags & nlp::kFaceFlagValid)) return;
  if (n < sizeof f) f.flags &= ~nlp::kFaceFlagEyeDir;   // older headset app: no eye fields
  if (face_socket_ == uintptr_t(INVALID_SOCKET)) {
    face_socket_ = uintptr_t(socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP));
    if (face_socket_ == uintptr_t(INVALID_SOCKET)) return;
  }
  uint8_t packet[16 + 896] = {};
  const size_t head = s_.face_header ? 16 : 0;
  if (head) packet[2] = 2;   // tracking type: face
  std::memcpy(packet + head, &f.time, 8);
  std::memcpy(packet + head + 8, f.weights, sizeof f.weights);
  // After the weights: 10 floats PICO leaves for its camera inputs, then the laughing probability.
  std::memcpy(packet + head + 8 + sizeof f.weights + 40, &f.laughing, 4);
  constexpr size_t kExt = 380;
  const uint32_t ext[3] = {0x45464C4Eu, f.source, f.flags};   // "NLFE"
  std::memcpy(packet + head + kExt, ext, sizeof ext);
  std::memcpy(packet + head + kExt + sizeof ext, f.eye_dir, sizeof f.eye_dir);
  static_assert(kExt + sizeof ext + sizeof f.eye_dir <= 892, "NewLink face fields inside PICO's reserved area");
  sockaddr_in to{};
  to.sin_family = AF_INET;
  to.sin_port = htons(uint16_t(s_.face_port));
  to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  sendto(SOCKET(face_socket_), reinterpret_cast<const char*>(packet), int(head + 896), 0,
         reinterpret_cast<const sockaddr*>(&to), sizeof to);
  if (!face_logged_) {
    face_logged_ = true;
    Log("face tracking: expressions sent to VRCFaceTracking on port " + std::to_string(s_.face_port) + " (" +
        (f.source == nlp::kFaceFb ? "Meta" : "PICO") + " weights" +
        (f.flags & nlp::kFaceFlagEyeDir ? ", per-eye gaze" : "") + ")");
  }
  face_packets_++;
  const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::steady_clock::now().time_since_epoch()).count();
  if (!face_report_ns_) face_report_ns_ = now;
  if (now - face_report_ns_ >= 10'000'000'000LL) {
    float top = 0;
    for (float v : f.weights) top = v > top ? v : top;
    // Jaw open: PICO's JawOpen (7) or Meta's JAW_DROP (24).
    Log("face tracking: " + std::to_string(face_packets_) + " packets in 10 s, jaw open " +
        std::to_string(f.weights[f.source == nlp::kFaceFb ? 24 : 7]) + ", largest weight " + std::to_string(top));
    face_packets_ = 0;
    face_report_ns_ = now;
  }
}
ControllerInput StreamServer::controller_input(int side) const { std::lock_guard<std::mutex> l(track_mu_); return input_[side & 1]; }

bool StreamServer::hand_mode(int side, TrackedPose* device, HandJointPose* joints) const {
  side &= 1;
  const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::steady_clock::now().time_since_epoch()).count();
  std::lock_guard<std::mutex> l(track_mu_);
  if (!hand_devices_ || !(s_.tracking & nlp::kTrackHands) || !hand_received_ns_[side] ||
      now - hand_received_ns_[side] > 200'000'000)
    return false;
  std::memcpy(joints, hand_joints_[side], sizeof hand_joints_[side]);
  TrackedPose t;
  t.valid = true;
  if (grip_to_aim_known_[side] && head_.valid) {
    // The hand's ray, as headsets draw it for hands: from a shoulder estimated from the head (17 cm to the side, 20 cm
    // down, 5 cm back, turned with the head's yaw only) through the point between the thumb and index knuckles, turned
    // a little more (1.5 degrees up, 3 degrees inwards). Then taken back to the grip a controller pointing that way
    // would have (aim from grip, measured on the controllers): the controller model's pointer follows the ray.
    using namespace hand_detail;
    const V up{0, 1, 0};
    V fwd = Rot(Q{head_.q[3], head_.q[0], head_.q[1], head_.q[2]}, V{0, 0, -1});
    fwd = Norm(V{fwd.x, 0, fwd.z});
    const V right = Cross(fwd, up);
    const float side_m = side == 0 ? -0.17f : 0.17f;
    const V shoulder = Add(Add(V{head_.p[0], head_.p[1], head_.p[2]}, Scale(right, side_m)),
                           Add(Scale(up, -0.20f), Scale(fwd, -0.05f)));
    const V origin = Scale(Add(V{joints[3].p[0], joints[3].p[1], joints[3].p[2]},
                               V{joints[7].p[0], joints[7].p[1], joints[7].p[2]}), 0.5f);
    const V z = Scale(Norm(Sub(origin, shoulder)), -1);            // -Z along the ray
    V y = Sub(up, Scale(z, Dot(up, z)));
    y = Norm(y);
    const Q ray_q = FromAxes(Cross(y, z), y, z);
    float ray[4] = {ray_q.x, ray_q.y, ray_q.z, ray_q.w};
    float tilt[4], turn[4], q_off[4], turned[4];
    AxisQuat(0, 1.5f, tilt);
    AxisQuat(1, side == 0 ? -3.0f : 3.0f, turn);
    QuatMul(turn, tilt, q_off);
    QuatMul(ray, q_off, turned);
    const float* a = grip_to_aim_q_[side];
    const float a_inv[4] = {-a[0], -a[1], -a[2], a[3]};
    QuatMul(turned, a_inv, t.q);
    float back[3];
    QuatRotate(t.q, grip_to_aim_p_[side], back);
    t.p[0] = origin.x - back[0];
    t.p[1] = origin.y - back[1];
    t.p[2] = origin.z - back[2];
  } else {
    // Controllers not seen yet (no aim from grip): the grip a controller held in this hand would have, from the palm.
    PalmToGrip(side == 0, joints[0].q, t.q);
    std::memcpy(t.p, joints[0].p, sizeof t.p);
  }
  t.timestamp_ns = head_.timestamp_ns;
  GripToTouchPose(t, side);
  *device = t;
  return true;
}
void StreamServer::SetRenderFov(int eye, const Fov& f) {
  bool changed;
  {
    std::lock_guard<std::mutex> l(track_mu_);
    Fov& r = render_fov_[eye & 1];
    changed = !render_fov_set_ || r.left != f.left || r.right != f.right || r.up != f.up || r.down != f.down;
    r = f;
    if (eye == 1) render_fov_set_ = true;
  }
  if (changed && app_ready_) SendStreamConfig();
}

Fov StreamServer::fov(int eye) const { std::lock_guard<std::mutex> l(track_mu_); return fov_[eye & 1]; }
void StreamServer::SetDisplayFov(int eye, const Fov& f) { std::lock_guard<std::mutex> l(track_mu_); fov_[eye & 1] = f; }
float StreamServer::ipd() const { std::lock_guard<std::mutex> l(track_mu_); return ipd_; }
std::string StreamServer::headset_model() const { std::lock_guard<std::mutex> l(track_mu_); return headset_model_; }

void StreamServer::SendStreamConfig() {
  nlp::StreamConfig c{};
  c.codec = s_.hevc ? nlp::kHevc : nlp::kH264;
  c.width = c.height = uint32_t(s_.EncodeSize());
  c.output_size = uint32_t(s_.eye_size);
  const nlp::EdgeWarp w = s_.Warp();
  if (w.on) {
    c.warp_center = w.center;
    c.warp_edge = w.edge;
  }
  c.color_mode = s_.color_mode;
  // The headset sharpens by default. When the PC already sharpens before encoding (PcSharpen), it asks the headset
  // not to (1: 0 %): sharpening twice only brings out the codec's noise.
  if (PcSharpen()) c.sharpen = 1;
  if (s_.saturation_pct > 0) c.saturation = uint32_t(std::min(300, s_.saturation_pct));
  c.super_resolution = s_.super_resolution;
  c.fps = float(s_.fps);
  c.bitrate_kbps = uint32_t(s_.bitrate_kbps);
  {
    std::lock_guard<std::mutex> l(track_mu_);
    for (int e = 0; e < 2; e++) {
      const Fov& f = render_fov_set_ ? render_fov_[e] : fov_[e];
      c.fov[e][0] = f.left; c.fov[e][1] = f.right; c.fov[e][2] = f.up; c.fov[e][3] = f.down;
    }
  }
  c.audio = (s_.audio_device != "off" ? nlp::kAudioToHeadset : 0u) | (!mic_name_.empty() ? nlp::kMicToPc : 0u) |
            (s_.mic_noise_suppression ? 0u : nlp::kMicNoNoiseSuppression);
  c.tracking = s_.tracking;
  if (app_ && app_->Send(nlp::kStreamConfig, &c, sizeof c)) {
    need_key_ = true;
    app_ready_ = true;
  }
}

void StreamServer::OnAppMessage(uint8_t type, const uint8_t* d, size_t n) {
  auto pose_of = [](const float* p, TrackedPose& t) {
    t.q[0] = p[0]; t.q[1] = p[1]; t.q[2] = p[2]; t.q[3] = p[3];
    t.p[0] = p[4]; t.p[1] = p[5]; t.p[2] = p[6];
    if (t.q[0] == 0 && t.q[1] == 0 && t.q[2] == 0 && t.q[3] == 0) t.q[3] = 1;
  };
  switch (type) {
    case nlp::kHeadsetInfo: {
      if (n < sizeof(nlp::HeadsetInfo)) return;
      nlp::HeadsetInfo i;
      std::memcpy(&i, d, sizeof i);
      float ipd;
      {
        std::lock_guard<std::mutex> l(track_mu_);
        for (int e = 0; e < 2; e++) {
          fov_[e].left = std::tan(i.fov[e][0]) * s_.fov_margin;
          fov_[e].right = std::tan(i.fov[e][1]) * s_.fov_margin;
          fov_[e].up = std::tan(i.fov[e][2]) * s_.fov_margin;
          fov_[e].down = std::tan(i.fov[e][3]) * s_.fov_margin;
        }
        ipd_ = ipd = std::fabs(i.eye_offset[1][0] - i.eye_offset[0][0]);
        headset_model_.assign(i.name, strnlen(i.name, sizeof i.name));   // ro.product.model
      }
      headset_gen_++;
      if (i.refresh_hz > 20) frame_period_ns_ = int64_t(1e9 / i.refresh_hz);
      int hs = 0;
      if (i.flags & nlp::kInfoSharpenOnPc) {
        const int chosen = (i.flags >> nlp::kInfoSharpenShift) & 0xFF;
        hs = chosen ? std::min(100, chosen - 1) : 100;
      }
      if (hs != headset_sharpen_pct_.exchange(hs) && s_.sharpen_pct <= 0)
        Log(i.flags & nlp::kInfoSharpenOnPc
                ? "headset enhances the video itself: sharpened " + std::to_string(hs) + "% before encoding"
                : std::string("headset sharpens the video itself: no sharpening before encoding"));
      char b[220];
      std::snprintf(b, sizeof b, "headset app: %.32s, %.0f Hz, recommended %ux%u, IPD %.1f mm, FOV %.3f %.3f %.3f %.3f rad",
                    i.name, i.refresh_hz, i.recommended_width, i.recommended_height, ipd * 1000, i.fov[0][0],
                    i.fov[0][1], i.fov[0][2], i.fov[0][3]);
      Log(b);
      SendStreamConfig();
      break;
    }
    case nlp::kTracking: {
      if (n < sizeof(nlp::Tracking)) return;
      pacer_.OnHeadsetFrame();
      nlp::Tracking t;
      std::memcpy(&t, d, sizeof t);
      std::lock_guard<std::mutex> l(track_mu_);
      TrackedPose h;
      h.valid = (t.head_flags & 1) != 0;
      pose_of(t.head, h);
      if (t.head_flags & 2) {
        std::memcpy(h.lin_vel, t.head_linear_velocity, 12);
        std::memcpy(h.ang_vel, t.head_angular_velocity, 12);
      }
      h.timestamp_ns = t.time;
      head_ = h;
      history_[history_pos_++ % history_.size()] = h;
      for (int s = 0; s < 2; s++) {
        const nlp::ControllerState& c = t.hand[s];
        TrackedPose p;
        p.valid = (c.flags & 2) != 0;
        pose_of(c.pose, p);
        TrackedPose aim;
        aim.valid = p.valid;
        pose_of(c.aim, aim);
        aim_[s] = aim;
        if (p.valid) {
          // Grip to aim, measured on the controller (the runtime keeps it fixed).
          const float inv[4] = {-p.q[0], -p.q[1], -p.q[2], p.q[3]};
          QuatMul(inv, aim.q, grip_to_aim_q_[s]);
          const float d[3] = {aim.p[0] - p.p[0], aim.p[1] - p.p[1], aim.p[2] - p.p[2]};
          QuatRotate(inv, d, grip_to_aim_p_[s]);
          if (!grip_to_aim_known_[s]) {
            grip_to_aim_known_[s] = true;
            char m[200];
            std::snprintf(m, sizeof m, "%s controller aim from grip: q %.3f %.3f %.3f %.3f, p %.3f %.3f %.3f m",
                          s == 0 ? "left" : "right", grip_to_aim_q_[s][0], grip_to_aim_q_[s][1], grip_to_aim_q_[s][2],
                          grip_to_aim_q_[s][3], grip_to_aim_p_[s][0], grip_to_aim_p_[s][1], grip_to_aim_p_[s][2]);
            Log(m);
          }
        }
        if (c.flags & 4) {
          std::memcpy(p.lin_vel, c.linear_velocity, 12);
          std::memcpy(p.ang_vel, c.angular_velocity, 12);
        }
        GripToTouchPose(p, s);
        p.timestamp_ns = p.valid ? t.time : 0;
        ctrl_[s] = p;
        ControllerInput& in = input_[s];
        in.active = (c.flags & 1) != 0;
        in.buttons = c.buttons;
        in.joy_x = c.stick_x;
        in.joy_y = c.stick_y;
        in.trigger = c.trigger;
        in.grip = c.grip;
      }
      tracking_gen_++;
      break;
    }
    case nlp::kStats: {
      if (n < sizeof(nlp::Stats)) return;
      nlp::Stats s;
      std::memcpy(&s, d, sizeof s);
      pacer_.OnStats(s.slack_p05_ms, s.frames_shown, frame_period_ns_);
      if (NowMs() - last_app_stats_ms_ >= 10000) {
        last_app_stats_ms_ = NowMs();
        char b[260];
        std::snprintf(b, sizeof b, "headset app: received %u, shown %u, replaced %u, decode %.2f ms, slack p05 %.2f avg %.2f ms, "
                      "%.1f Mb/s, vsync offset %.2f ms%s", s.frames_received, s.frames_shown, s.frames_replaced,
                      s.decode_ms, s.slack_p05_ms, s.slack_avg_ms, s.network_kbps / 1000, pacer_.offset_ns() / 1e6,
                      pacer_.locked() ? ", locked" : "");
        Log(b);
      }
      break;
    }
    case nlp::kKeyFrameRequest:
      need_key_ = true;
      break;
    case nlp::kAudioSettings: {
      if (n < sizeof(nlp::AudioSettings)) return;
      nlp::AudioSettings a;
      std::memcpy(&a, d, sizeof a);
      if (a.flags & nlp::kAudioByUser) {
        // Changed in the headset menu: taken as the setting, and handed to the app.
        headset_volume_ = int(std::min<uint32_t>(a.volume, 100));
        mic_enabled_ = a.mic != 0;
        menu_audio_ms_ = NowMs();
        WriteHeadsetAudio(headset_volume_, mic_enabled_);
        Log("headset menu: volume " + std::to_string(headset_volume_) + "%, microphone " + (mic_enabled_ ? "on" : "muted"));
      } else {
        // The headset can take them: it gets the app's values, and the PC stops scaling its sound.
        headset_audio_settings_ = true;
        SendAudioSettings();
      }
      break;
    }
    case nlp::kFace:
      SendFace(d, n);
      break;
    case nlp::kBody: {
      if (n < sizeof(nlp::Body)) return;
      nlp::Body b;
      std::memcpy(&b, d, sizeof b);
      std::lock_guard<std::mutex> l(track_mu_);
      body_received_ns_ = (b.flags & 1) ? std::chrono::duration_cast<std::chrono::nanoseconds>(
                                              std::chrono::steady_clock::now().time_since_epoch()).count()
                                        : 0;
      for (uint32_t j = 0; j < nlp::kBodyJoints && j < b.joint_count; j++) {
        TrackedPose p;
        pose_of(b.joints[j].pose, p);
        p.valid = (b.joints[j].flags & 3) == 3;   // orientation and position valid
        p.timestamp_ns = p.valid ? b.time : 0;
        body_[j] = p;
      }
      if (!body_logged_ && (b.flags & 1)) {
        body_logged_ = true;
        Log(std::string("body tracking: joints received") + ((b.flags & 2) ? "" : " (not all tracked yet)"));
      }
      break;
    }
    case nlp::kGaze: {
      if (n < sizeof(nlp::Gaze)) return;
      nlp::Gaze g;
      std::memcpy(&g, d, sizeof g);
      std::lock_guard<std::mutex> l(track_mu_);
      gaze_[gaze_pos_++ % gaze_.size()] = g;
      gaze_ms_ = NowMs();
      if (g.flags & 1) gaze_valid_ms_ = gaze_ms_;
      break;
    }
    case nlp::kHands: {
      if (n < sizeof(nlp::Hands)) return;
      nlp::Hands h;
      std::memcpy(&h, d, sizeof h);
      const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                              std::chrono::steady_clock::now().time_since_epoch()).count();
      std::lock_guard<std::mutex> l(track_mu_);
      for (int s = 0; s < 2; s++) {
        const bool tracked = (h.flags[s] & 1) != 0 && (h.joints[s][0].flags & 3) == 3;
        if (tracked) {
          for (uint32_t j = 0; j < nlp::kHandJoints && j < uint32_t(kTrackedHandJoints); j++) {
            const float* p = h.joints[s][j].pose;
            HandJointPose& o = hand_joints_[s][j];
            o.q[0] = p[0]; o.q[1] = p[1]; o.q[2] = p[2]; o.q[3] = p[3];
            o.p[0] = p[4]; o.p[1] = p[5]; o.p[2] = p[6];
          }
          hand_smoother_[s].Apply(hand_joints_[s], h.time, float(hand_smoothing_pct_) / 100.0f);
          hand_received_ns_[s] = now;
        } else {
          hand_smoother_[s].Reset();
        }
        // Logged when this hand starts or stops standing in for its controller (with what the controller reports then:
        // PICO keeps a set-down controller's pose valid).
        if (tracked != hand_mode_logged_[s]) {
          hand_mode_logged_[s] = tracked;
          Log(std::string(s == 0 ? "left" : "right") + (tracked ? " hand tracked: replaces the controller" : " controller back") +
              " (controller pose " + (ctrl_[s].valid ? "valid" : "not valid") + ", " + (input_[s].active ? "active" : "not active") + ")");
        }
      }
      break;
    }
    case nlp::kMicrophone: {
      if (n < sizeof(nlp::AudioHeader)) return;
      nlp::AudioHeader h;
      std::memcpy(&h, d, sizeof h);
      size_t frames = (n - sizeof h) / (2 * size_t(h.channels ? h.channels : 1));
      const int16_t* in = reinterpret_cast<const int16_t*>(d + sizeof h);
      if (h.channels == 2) {
        PushMic(in, frames);
      } else if (h.channels == 1) {
        std::vector<int16_t> st(frames * 2);
        for (size_t i = 0; i < frames; i++) st[i * 2] = st[i * 2 + 1] = in[i];
        PushMic(st.data(), frames);
      }
      break;
    }
    default:
      break;
  }
}

void StreamServer::Haptic(int side, float amplitude, float duration_s, float frequency) {
  nlp::Haptics h{};
  h.hand = uint8_t(side & 1);
  h.amplitude = amplitude;
  h.duration_s = duration_s;
  h.frequency = frequency;
  if (app_ && app_ready_) app_->Send(nlp::kHaptics, &h, sizeof h);
}

bool StreamServer::EnsureEyePipeline(int e, std::string* err) {
  EyePipe& p = eye_[e];
  if (p.ready) return true;
  const nlp::EdgeWarp warp = s_.Warp();
  const int enc = s_.EncodeSize();
  D3D11_TEXTURE2D_DESC cd{};
  cd.Width = cd.Height = UINT(s_.eye_size);
  cd.MipLevels = warp.on ? 0 : 1;   // 0: the full chain, for the warp's downsampled borders
  cd.ArraySize = 1;
  cd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  cd.SampleDesc.Count = 1;
  cd.Usage = D3D11_USAGE_DEFAULT;
  cd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
  cd.MiscFlags = warp.on ? D3D11_RESOURCE_MISC_GENERATE_MIPS : 0;
  p.copy.Reset();
  p.rtv.Reset();
  p.copy_srv.Reset();
  p.warped.Reset();
  p.warped_rtv.Reset();
  if (FAILED(device_->CreateTexture2D(&cd, nullptr, &p.copy)) || FAILED(device_->CreateRenderTargetView(p.copy.Get(), nullptr, &p.rtv))) {
    *err = "eye texture";
    return false;
  }
  p.sharp.Reset();
  p.sharp_rtv.Reset();
  p.sharp_srv.Reset();
  if (FAILED(device_->CreateShaderResourceView(p.copy.Get(), nullptr, &p.copy_srv))) {
    *err = "eye texture view";
    return false;
  }
  {
    // Sharpened copy of the eye image, same size: with edge compression `sharp`, which the warp reads (mipmaps
    // included), else `warped`, which the colour converter takes instead. Made even while sharpening is off, so that
    // it can start when the headset asks for it (kInfoSharpenOnPc) or the setting changes, without a new pipeline.
    D3D11_TEXTURE2D_DESC wd = cd;
    ComPtr<ID3D11Texture2D>& tex = warp.on ? p.sharp : p.warped;
    ComPtr<ID3D11RenderTargetView>& rtv = warp.on ? p.sharp_rtv : p.warped_rtv;
    if ((!sharpen_ps_ && !InitSharpen(err)) || FAILED(device_->CreateTexture2D(&wd, nullptr, &tex)) ||
        FAILED(device_->CreateRenderTargetView(tex.Get(), nullptr, &rtv)) ||
        (warp.on && FAILED(device_->CreateShaderResourceView(p.sharp.Get(), nullptr, &p.sharp_srv)))) {
      if (err->empty()) *err = "sharpening textures";
      return false;
    }
  }
  if (warp.on) {
    D3D11_TEXTURE2D_DESC wd = cd;
    wd.Width = wd.Height = UINT(enc);
    wd.MipLevels = 1;
    wd.MiscFlags = 0;
    if ((!warp_ps_ && !InitWarp(err)) ||
        FAILED(device_->CreateTexture2D(&wd, nullptr, &p.warped)) ||
        FAILED(device_->CreateRenderTargetView(p.warped.Get(), nullptr, &p.warped_rtv))) {
      if (err->empty()) *err = "warp textures";
      return false;
    }
  }
  // Without edge compression the colour converter also scales: SteamVR renders eye_size, the encoder gets
  // EncodeSize(). With it, the warp pass already made the picture EncodeSize().
  const int conv_in = warp.on ? enc : s_.eye_size;
  const bool ten_bit = s_.hevc && s_.ten_bit;
  if (!p.conv.Init(device_.Get(), ctx_.Get(), conv_in, conv_in, cd.Format, enc, enc, err, ten_bit)) return false;
  EncoderConfig ec;
  ec.width = ec.height = enc;
  ec.fps = s_.fps;
  ec.bitrate_kbps = s_.bitrate_kbps;
  ec.hevc = s_.hevc;
  ec.min_qp = s_.min_qp;
  ec.ten_bit = ten_bit;
  ec.zone_qp = s_.zone_qp;
  ec.edge_qp = s_.edge_qp;
  ec.nvenc_preset = s_.nvenc_preset;
  std::string note;
  p.enc = CreateEncoder(ec, err, &note);
  if (e == 0 && !note.empty()) Log("encoder: " + note + ", Media Foundation is used instead");
  if (!p.enc) return false;
  p.enc_kbps = ec.bitrate_kbps;
  p.calib.Reset(s_.fps);
  p.calib_logged = 1.0f;
  if (e == 0)
    Log("encoder: " + p.enc->name() + (ten_bit ? ", 10-bit" : "") + (ZoneQp(*p.enc) ? ", QP map " + std::to_string(s_.zone_qp) + " in the sharp zone, " + std::to_string(s_.edge_qp) + " at the borders" : "") + ", " + std::to_string(enc) + " px per eye (rendered " + std::to_string(s_.eye_size) +
        (warp.on ? ", edges compressed, centre " + std::to_string(int(warp.center * 100 + 0.5f)) + "% of the picture at " +
                       std::to_string(int(warp.k * 100 + 0.5f)) + "% density"
         : enc < s_.eye_size ? ", upscaled by the headset" : "") + "), " + std::to_string(s_.bitrate_kbps) + " kb/s per eye" +
        (PcSharpen() ? ", sharpened " + std::to_string(SharpenPct()) + "% before encoding" : ""));
  p.ready = true;
  need_key_ = true;
  return true;
}

// Layer compositing: each submitted layer (scene first, then overlays such as the SteamVR dashboard) is drawn over
// the whole eye image, scaled from its valid region; overlays are alpha blended.
static const char kComposeHlsl[] =
    "cbuffer B : register(b0) { float4 uvb; float opaque; float to_srgb; float2 pad; };\n"
    "Texture2D t : register(t0);\n"
    "SamplerState s : register(s0);\n"
    "struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "V vs(uint id : SV_VertexID) {\n"
    "  float2 k = float2(id & 1, id >> 1);\n"
    "  V o;\n"
    "  o.pos = float4(k.x * 2 - 1, 1 - k.y * 2, 0, 1);\n"
    "  o.uv = float2(lerp(uvb.x, uvb.y, k.x), lerp(uvb.z, uvb.w, k.y));\n"
    "  return o;\n"
    "}\n"
    "float4 ps(V i) : SV_Target {\n"
    "  float4 c = t.Sample(s, i.uv);\n"
    "  if (to_srgb > 0.5) c.rgb = lerp(1.055 * pow(abs(c.rgb), 1.0 / 2.4) - 0.055, c.rgb * 12.92, step(c.rgb, 0.0031308));\n"
    "  return opaque > 0.5 ? float4(c.rgb, 1) : c;\n"
    "}\n";

// Edge compression (nl_protocol.h, EdgeWarp): each pixel of the encoded picture samples the full eye image where the
// inverse mapping puts it. Trilinear sampling from the mip chain keeps the compressed borders from aliasing.
static const char kWarpHlsl[] =
    "cbuffer W : register(b0) { float h; float a; float k; float q; float r; float e; float2 pad; };\n"
    "cbuffer F : register(b1) { float2 fc; float2 fpad; };\n"
    "Texture2D t : register(t0);\n"
    "SamplerState s : register(s0);\n"
    "struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "V vs(uint id : SV_VertexID) {\n"
    "  float2 k2 = float2((id << 1) & 2, id & 2);\n"
    "  V o;\n"
    "  o.pos = float4(k2.x * 2 - 1, 1 - k2.y * 2, 0, 1);\n"
    "  o.uv = k2;\n"
    "  return o;\n"
    "}\n"
    // EdgeWarp::Inverse: the centre zone at c (0.5 without foveated encoding).
    "float unwarp(float v, float c) {\n"
    "  float G = v * r - (k * h + k * (c - h) * (1 + e) * 0.5);\n"
    "  float sg = G < 0 ? -1 : 1;\n"
    "  float g = abs(G);\n"
    "  float qs = (e * k - k) / (2 * ((sg > 0 ? 1 - c : c) - h));\n"
    "  float kh = k * h;\n"
    "  float d = g / k;\n"
    "  if (g > kh) { float g2 = g - kh; d = h + 2 * g2 / (k + sqrt(max(k * k + 4 * qs * g2, 0))); }\n"
    "  return c + sg * d;\n"
    "}\n"
    "float4 ps(V i) : SV_Target { return float4(t.Sample(s, float2(unwarp(i.uv.x, fc.x), unwarp(i.uv.y, fc.y))).rgb, 1); }\n";

// Sharpening before encoding: contrast-adaptive sharpening (after AMD FidelityFX CAS) on the brightness of the encoded
// (sRGB) values, as in the headset app. The four neighbours are subtracted with a weight that shrinks where the local
// contrast is already high; the change in brightness goes to the three channels alike (colours keep their hue), never
// past the neighbours' range (no halo), and tiny contrasts (noise, banding) are left alone so the encoder does not
// spend bits on them. Same strength curve as the headset app's: 0.2 at 100 %, about 0.16 at 65 %. With edge
// compression it fades out past the sharp zone (centre c, half size h, of the picture): the borders are shrunk next,
// and sharpened detail shrunk that much only turns into noise the codec cannot keep.
static const char kSharpenHlsl[] = R"(
cbuffer S : register(b0) { float w; float2 c; float h; };
Texture2D t : register(t0);
static const float3 kY = float3(0.299, 0.587, 0.114);
float3 at(int2 p) { uint W, H; t.GetDimensions(W, H); return t.Load(int3(clamp(p, int2(0, 0), int2(W - 1, H - 1)), 0)).rgb; }
float4 ps(float4 pos : SV_Position) : SV_Target {
  int2 p = int2(pos.xy);
  uint W, H;
  t.GetDimensions(W, H);
  float2 z = abs(pos.xy / float2(W, H) - c) - h;
  float fade = 1 - smoothstep(0, 0.05, max(z.x, z.y));
  float3 col = at(p);
  float yc = dot(col, kY), yn = dot(at(p + int2(0, -1)), kY), ys = dot(at(p + int2(0, 1)), kY);
  float yl = dot(at(p + int2(-1, 0)), kY), yr = dot(at(p + int2(1, 0)), kY);
  float mn = min(yc, min(min(yn, ys), min(yl, yr))), mx = max(yc, max(max(yn, ys), max(yl, yr)));
  float amp = sqrt(saturate(min(mn, 1 - mx) / max(mx, 1e-4)));
  float k = -amp * w * fade;
  float y = clamp((yc + k * (yn + ys + yl + yr)) / (1 + 4 * k), mn, mx);
  float gate = smoothstep(0.008, 0.03, mx - mn) * smoothstep(0.04, 0.12, mx);   // none in the darkest areas
  return float4(saturate(col + (y - yc) * gate), 1);
}
)";

bool StreamServer::InitSharpen(std::string* err) {
  if (!warp_vs_ && !InitWarp(err)) return false;   // its full-screen triangle
  ComPtr<ID3DBlob> psb, eb;
  if (FAILED(D3DCompile(kSharpenHlsl, sizeof(kSharpenHlsl) - 1, "sharpen", nullptr, nullptr, "ps", "ps_5_0", 0, 0, &psb, &eb))) {
    *err = eb ? std::string(static_cast<const char*>(eb->GetBufferPointer()), eb->GetBufferSize()) : "D3DCompile(sharpen) failed";
    return false;
  }
  device_->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &sharpen_ps_);
  const float c[4] = {0.2f * std::sqrt(std::min(100, SharpenPct()) / 100.0f), 0.5f, 0.5f, 2.0f};
  D3D11_BUFFER_DESC bd{};
  bd.ByteWidth = sizeof c;
  bd.Usage = D3D11_USAGE_DEFAULT;   // the sharp zone is set per frame (DrawSharpen)
  bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  D3D11_SUBRESOURCE_DATA sd{c, 0, 0};
  device_->CreateBuffer(&bd, &sd, &sharpen_cb_);
  if (!sharpen_ps_ || !sharpen_cb_) { *err = "sharpening shader"; return false; }
  return true;
}

// Call with gpu_mu_ held.
void StreamServer::DrawSharpen(EyePipe& p, float cx, float cy) {
  const nlp::EdgeWarp warp = s_.Warp();
  const float c[4] = {0.2f * std::sqrt(std::min(100, SharpenPct()) / 100.0f), cx, cy, warp.on ? warp.h : 2.0f};
  ctx_->UpdateSubresource(sharpen_cb_.Get(), 0, nullptr, c, 0, 0);
  ID3D11Texture2D* dst = p.sharp ? p.sharp.Get() : p.warped.Get();
  D3D11_TEXTURE2D_DESC d;
  dst->GetDesc(&d);
  D3D11_VIEWPORT vp{0, 0, float(d.Width), float(d.Height), 0, 1};
  ID3D11RenderTargetView* rtv = p.sharp ? p.sharp_rtv.Get() : p.warped_rtv.Get();
  ctx_->OMSetRenderTargets(1, &rtv, nullptr);
  ctx_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
  ctx_->RSSetViewports(1, &vp);
  ctx_->RSSetState(raster_.Get());
  ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  ctx_->IASetInputLayout(nullptr);
  ctx_->VSSetShader(warp_vs_.Get(), nullptr, 0);
  ctx_->PSSetShader(sharpen_ps_.Get(), nullptr, 0);
  ID3D11Buffer* cb = sharpen_cb_.Get();
  ctx_->PSSetConstantBuffers(0, 1, &cb);
  ID3D11ShaderResourceView* srv = p.copy_srv.Get();
  ctx_->PSSetShaderResources(0, 1, &srv);
  ctx_->Draw(3, 0);
  ID3D11ShaderResourceView* none = nullptr;
  ctx_->PSSetShaderResources(0, 1, &none);
  ctx_->OMSetRenderTargets(0, nullptr, nullptr);
}

bool StreamServer::InitWarp(std::string* err) {
  ComPtr<ID3DBlob> vsb, psb, eb;
  if (FAILED(D3DCompile(kWarpHlsl, sizeof(kWarpHlsl) - 1, "warp", nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vsb, &eb)) ||
      FAILED(D3DCompile(kWarpHlsl, sizeof(kWarpHlsl) - 1, "warp", nullptr, nullptr, "ps", "ps_5_0", 0, 0, &psb, &eb))) {
    *err = eb ? std::string(static_cast<const char*>(eb->GetBufferPointer()), eb->GetBufferSize()) : "D3DCompile(warp) failed";
    return false;
  }
  device_->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &warp_vs_);
  device_->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &warp_ps_);
  const nlp::EdgeWarp w = s_.Warp();
  const float c[8] = {w.h, w.a, w.k, w.q, w.r, w.edge, 0, 0};
  D3D11_BUFFER_DESC bd{};
  bd.ByteWidth = sizeof c;
  bd.Usage = D3D11_USAGE_IMMUTABLE;
  bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  D3D11_SUBRESOURCE_DATA sd{c, 0, 0};
  device_->CreateBuffer(&bd, &sd, &warp_cb_);
  D3D11_BUFFER_DESC fd{};
  fd.ByteWidth = 16;
  fd.Usage = D3D11_USAGE_DEFAULT;
  fd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  const float mid[4] = {0.5f, 0.5f, 0, 0};
  D3D11_SUBRESOURCE_DATA fsd{mid, 0, 0};
  device_->CreateBuffer(&fd, &fsd, &fovea_cb_);
  if (!warp_vs_ || !warp_ps_ || !warp_cb_ || !fovea_cb_) { *err = "warp shaders"; return false; }
  return true;
}

// Call with gpu_mu_ held.
void StreamServer::DrawWarp(EyePipe& p, float cx, float cy) {
  ID3D11ShaderResourceView* src = PcSharpen() ? p.sharp_srv.Get() : p.copy_srv.Get();   // sharpened first, if so
  ctx_->GenerateMips(src);
  D3D11_TEXTURE2D_DESC d;
  p.warped->GetDesc(&d);
  D3D11_VIEWPORT vp{0, 0, float(d.Width), float(d.Height), 0, 1};
  ID3D11RenderTargetView* rtv = p.warped_rtv.Get();
  ctx_->OMSetRenderTargets(1, &rtv, nullptr);
  ctx_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
  ctx_->RSSetViewports(1, &vp);
  ctx_->RSSetState(raster_.Get());
  ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  ctx_->IASetInputLayout(nullptr);
  ctx_->VSSetShader(warp_vs_.Get(), nullptr, 0);
  ctx_->PSSetShader(warp_ps_.Get(), nullptr, 0);
  // The centre zone, exactly as the headset will read it from the video header, both aligned on whole pixels.
  const nlp::EdgeWarp w = s_.Warp();
  const float fc[4] = {w.Align(cx, s_.eye_size), w.Align(cy, s_.eye_size), 0, 0};
  ctx_->UpdateSubresource(fovea_cb_.Get(), 0, nullptr, fc, 0, 0);
  ID3D11Buffer* cbs[2] = {warp_cb_.Get(), fovea_cb_.Get()};
  ctx_->PSSetConstantBuffers(0, 2, cbs);
  ID3D11SamplerState* smp = sampler_.Get();
  ctx_->PSSetSamplers(0, 1, &smp);
  ctx_->PSSetShaderResources(0, 1, &src);
  ctx_->Draw(3, 0);
  ID3D11ShaderResourceView* none = nullptr;
  ctx_->PSSetShaderResources(0, 1, &none);
  ctx_->OMSetRenderTargets(0, nullptr, nullptr);
}

bool StreamServer::InitCompositor(std::string* err) {
  ComPtr<ID3DBlob> vsb, psb, eb;
  if (FAILED(D3DCompile(kComposeHlsl, sizeof(kComposeHlsl) - 1, "compose", nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vsb, &eb)) ||
      FAILED(D3DCompile(kComposeHlsl, sizeof(kComposeHlsl) - 1, "compose", nullptr, nullptr, "ps", "ps_5_0", 0, 0, &psb, &eb))) {
    *err = eb ? std::string(static_cast<const char*>(eb->GetBufferPointer()), eb->GetBufferSize()) : "D3DCompile failed";
    return false;
  }
  device_->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs_);
  device_->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps_);
  D3D11_BUFFER_DESC bd{};
  bd.ByteWidth = 32;
  bd.Usage = D3D11_USAGE_DEFAULT;
  bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  device_->CreateBuffer(&bd, nullptr, &cb_);
  D3D11_SAMPLER_DESC sd{};
  sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
  sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  sd.MaxLOD = D3D11_FLOAT32_MAX;
  device_->CreateSamplerState(&sd, &sampler_);
  D3D11_BLEND_DESC bl{};
  bl.RenderTarget[0].BlendEnable = TRUE;
  bl.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
  bl.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
  bl.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
  bl.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
  bl.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
  bl.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
  bl.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
  device_->CreateBlendState(&bl, &blend_);
  D3D11_RASTERIZER_DESC rd{};
  rd.FillMode = D3D11_FILL_SOLID;
  rd.CullMode = D3D11_CULL_NONE;
  device_->CreateRasterizerState(&rd, &raster_);
  return vs_ && ps_ && cb_ && sampler_ && blend_ && raster_;
}

ID3D11ShaderResourceView* StreamServer::ViewOf(ID3D11Texture2D* t, bool* linear) {
  auto it = srv_cache_.find(t);
  if (it != srv_cache_.end()) { *linear = it->second.linear; return it->second.srv.Get(); }
  if (srv_cache_.size() > 64) srv_cache_.clear();
  D3D11_TEXTURE2D_DESC d;
  t->GetDesc(&d);
  D3D11_SHADER_RESOURCE_VIEW_DESC v{};
  // A typed texture only takes views of its own format; typeless ones get the matching UNORM format.
  bool typeless = d.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS || d.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS ||
                  d.Format == DXGI_FORMAT_B8G8R8X8_TYPELESS || d.Format == DXGI_FORMAT_R10G10B10A2_TYPELESS ||
                  d.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS;
  v.Format = typeless ? TypedFormat(d.Format) : d.Format;
  v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
  v.Texture2D.MipLevels = 1;
  CachedView c;
  c.tex = t;
  // Views that decode to linear light (sRGB, float) are encoded back to sRGB in the shader.
  c.linear = v.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || v.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
             v.Format == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB || v.Format == DXGI_FORMAT_R16G16B16A16_FLOAT;
  if (FAILED(device_->CreateShaderResourceView(t, &v, &c.srv))) {
    Log("cannot read a layer texture (format " + std::to_string(int(d.Format)) + ")");
    return nullptr;
  }
  *linear = c.linear;
  return (srv_cache_[t] = c).srv.Get();
}

// Debug aid: when %TEMP%\newlink-snapshot.request exists, writes the left eye image to %TEMP%\newlink-snapshot.bmp
// (as submitted by SteamVR, before encoding) and deletes the request file.
void StreamServer::MaybeSnapshot() {
  if (NowMs() - last_snapshot_check_ms_ < 1000) return;
  last_snapshot_check_ms_ = NowMs();
  char tmp[MAX_PATH];
  GetTempPathA(MAX_PATH, tmp);
  std::string req = std::string(tmp) + "newlink-snapshot.request", out = std::string(tmp) + "newlink-snapshot.bmp";
  if (GetFileAttributesA(req.c_str()) == INVALID_FILE_ATTRIBUTES) return;
  DeleteFileA(req.c_str());
  ID3D11Texture2D* src = eye_[0].copy.Get();
  if (!src) return;
  D3D11_TEXTURE2D_DESC d;
  src->GetDesc(&d);
  if (d.Format != DXGI_FORMAT_R8G8B8A8_UNORM && d.Format != DXGI_FORMAT_B8G8R8A8_UNORM && d.Format != DXGI_FORMAT_B8G8R8X8_UNORM) {
    Log("snapshot: unsupported format " + std::to_string(int(d.Format)));
    return;
  }
  d.Usage = D3D11_USAGE_STAGING;
  d.BindFlags = 0;
  d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  d.MiscFlags = 0;
  ComPtr<ID3D11Texture2D> st;
  if (FAILED(device_->CreateTexture2D(&d, nullptr, &st))) return;
  ctx_->CopyResource(st.Get(), src);
  D3D11_MAPPED_SUBRESOURCE m;
  if (FAILED(ctx_->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) return;
  int w = int(d.Width), h = int(d.Height);
  std::vector<uint8_t> px(size_t(w) * h * 3);
  bool rgba = d.Format == DXGI_FORMAT_R8G8B8A8_UNORM;
  for (int y = 0; y < h; y++) {
    const uint8_t* row = static_cast<const uint8_t*>(m.pData) + size_t(m.RowPitch) * y;
    uint8_t* o = px.data() + size_t(h - 1 - y) * w * 3;  // bottom-up
    for (int x = 0; x < w; x++) {
      const uint8_t* p = row + x * 4;
      o[x * 3 + 0] = rgba ? p[2] : p[0];
      o[x * 3 + 1] = p[1];
      o[x * 3 + 2] = rgba ? p[0] : p[2];
    }
  }
  ctx_->Unmap(st.Get(), 0);
  FILE* f = std::fopen(out.c_str(), "wb");
  if (!f) return;
  uint32_t size = uint32_t(54 + px.size());
  uint8_t hdr[54] = {'B', 'M'};
  std::memcpy(hdr + 2, &size, 4);
  uint32_t off = 54, info = 40, planes_bpp = 1 | (24 << 16), img = uint32_t(px.size());
  std::memcpy(hdr + 10, &off, 4);
  std::memcpy(hdr + 14, &info, 4);
  std::memcpy(hdr + 18, &w, 4);
  std::memcpy(hdr + 22, &h, 4);
  std::memcpy(hdr + 26, &planes_bpp, 4);
  std::memcpy(hdr + 34, &img, 4);
  std::fwrite(hdr, 1, 54, f);
  std::fwrite(px.data(), 1, px.size(), f);
  std::fclose(f);
  Log("snapshot written to " + out);
}

bool StreamServer::SubmitFrame(const FrameLayer* layers, int count, const TrackedPose& render_pose) {
  if (!streaming() || !device_ || count <= 0) return false;
  {
    std::lock_guard<std::mutex> ll(live_mu_);
    live_.presented++;
  }
  // Both eyes' eye images must be free (frames are paired by index in the headset). An eye image is free once its
  // encoder has turned the previous one into NV12, at the start of its encode: the new frame then waits for the
  // encoder to finish (a few ms when SteamVR presents early or an encode runs long) and is encoded right after.
  // Waiting for the whole previous encode and send instead left out 1 to 3 % of the frames, whenever they had not
  // finished. This runs inside SteamVR's Present: waiting here long (up to 20 ms before 0.1.2) held the
  // compositor past its vsync, and SteamVR then fell to about 60 pictures per second on a 90 Hz headset. A frame that
  // finds the eye image still taken after a short wait (the encoder two frames behind) is left out instead: the
  // headset keeps showing the previous picture, reprojected to the head, and SteamVR keeps its rate.
  for (auto& p : eye_) {
    std::unique_lock<std::mutex> l(p.mu);
    if (!p.cv.wait_for(l, std::chrono::milliseconds(kEncoderWaitMs), [&] { return p.copy_free; })) {
      busy_skips_++;
      live_busy_skips_++;
      return false;
    }
  }
  // The network is far behind: this frame would only wait behind the others. Nothing is written, so the queue is
  // sampled here to see it drain.
  if (rate_skip_) {
    SampleRate();
    if (rate_skip_) { rate_skips_++; live_rate_skips_++; return false; }
  }
  // Headset pose sample closest to the pose SteamVR rendered with.
  TrackedPose match = render_pose;
  {
    std::lock_guard<std::mutex> l(track_mu_);
    float best = 1e9f;
    for (auto& h : history_) {
      if (!h.timestamp_ns) continue;
      // q and -q are the same rotation, and SteamVR's matrix gives back the sign with w >= 0 while the headset's may
      // be either: compare up to the sign. Comparing the raw components picked a wrong sample whenever the head faced
      // the direction where w changes sign, and the picture was then shown tens of degrees off (the "jumps").
      float d = 0, dq_same = 0, dq_flip = 0;
      for (int i = 0; i < 3; i++) d += std::fabs(h.p[i] - render_pose.p[i]);
      for (int i = 0; i < 4; i++) {
        dq_same += std::fabs(h.q[i] - render_pose.q[i]);
        dq_flip += std::fabs(h.q[i] + render_pose.q[i]);
      }
      d += std::min(dq_same, dq_flip);
      if (d < best) { best = d; match = h; }
    }
    // How far SteamVR's render pose is from the nearest headset sample (0 when it renders at a sample, as it should).
    match_sum_ += best;
    match_max_ = std::max(match_max_, best);
    match_n_++;
    if (NowMs() - last_match_log_ms_ >= 10000) {
      char b[120];
      std::snprintf(b, sizeof b, "render pose vs headset sample: mean %.5f, max %.5f", match_sum_ / std::max(1, match_n_), match_max_);
      Log(b);
      last_match_log_ms_ = NowMs();
      match_sum_ = match_max_ = 0;
      match_n_ = 0;
    }
  }
  if (resize_pending_) ApplyPendingResize();
  std::string err;
  {
    std::lock_guard<std::mutex> g(gpu_mu_);
    if (!vs_ && !InitCompositor(&err)) { Log("compositor: " + err); return false; }
    D3D11_VIEWPORT vp{0, 0, float(s_.eye_size), float(s_.eye_size), 0, 1};
    ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ctx_->IASetInputLayout(nullptr);
    ctx_->VSSetShader(vs_.Get(), nullptr, 0);
    ctx_->PSSetShader(ps_.Get(), nullptr, 0);
    ctx_->VSSetConstantBuffers(0, 1, cb_.GetAddressOf());
    ctx_->PSSetConstantBuffers(0, 1, cb_.GetAddressOf());
    ctx_->PSSetSamplers(0, 1, sampler_.GetAddressOf());
    ctx_->RSSetState(raster_.Get());
    ctx_->RSSetViewports(1, &vp);
    for (int e = 0; e < 2; e++) {
      if (!eye_[e].ready && SteadyMs() < pipeline_retry_ms_) return false;
      if (!EnsureEyePipeline(e, &err)) {
        // Retried every 2 s, not every frame (a refused encoder would be opened 90 times a second); logged when the
        // reason changes, and shown to the PC app through driver-live.json.
        pipeline_retry_ms_ = SteadyMs() + 2000;
        if (err != pipeline_err_) {
          pipeline_err_ = err;
          Log("pipeline: " + err);
          SetEncoderStatus("", err);
        }
        return false;
      }
      if (!pipeline_err_.empty() && eye_[0].ready && eye_[1].ready) {
        pipeline_err_.clear();
        SetEncoderStatus((eye_[0].enc ? eye_[0].enc->name() : std::string()), "");
      }
      ctx_->OMSetRenderTargets(1, eye_[e].rtv.GetAddressOf(), nullptr);
      for (int i = 0; i < count; i++) {
        if (!layers[i].tex[e]) continue;
        bool linear = false;
        ID3D11ShaderResourceView* srv = ViewOf(layers[i].tex[e], &linear);
        if (!srv) continue;
        float c[8] = {layers[i].bounds[e][0], layers[i].bounds[e][1], layers[i].bounds[e][2], layers[i].bounds[e][3],
                      i == 0 ? 1.0f : 0.0f, linear ? 1.0f : 0.0f, 0, 0};
        ctx_->UpdateSubresource(cb_.Get(), 0, nullptr, c, 0, 0);
        ctx_->OMSetBlendState(i == 0 ? nullptr : blend_.Get(), nullptr, 0xFFFFFFFF);
        ctx_->PSSetShaderResources(0, 1, &srv);
        ctx_->Draw(4, 0);
      }
    }
    ID3D11ShaderResourceView* none = nullptr;
    ctx_->PSSetShaderResources(0, 1, &none);
    ctx_->OMSetRenderTargets(0, nullptr, nullptr);
    ctx_->Flush();
    MaybeSnapshot();
  }
  bool key = need_key_.exchange(false);
  uint32_t idx = frame_index_++;
  uint8_t fovea_xy[2][2] = {{128, 128}, {128, 128}};
  bool fovea = false;
  if (s_.Warp().on) FoveaFor(match, fovea_xy, &fovea);
  for (int e = 0; e < 2; e++) {
    EyePipe& p = eye_[e];
    std::lock_guard<std::mutex> l(p.mu);
    p.fovea = fovea;
    p.fovea_xy[0] = fovea_xy[e][0];
    p.fovea_xy[1] = fovea_xy[e][1];
    p.frame = idx;
    p.pose = match;
    p.key = key;
    p.has_job = true;
    p.copy_free = false;
    if (p.encoding) { queued_frames_++; live_waited_++; }   // counted per eye
    p.cv.notify_all();
  }
  return true;
}

void StreamServer::ApplyPendingResize() {
  {
    std::lock_guard<std::mutex> g(gpu_mu_);
    // Jobs only come from SubmitFrame (this thread): once both encoders are idle, none starts until the rebuild is done.
    for (auto& p : eye_) {
      std::lock_guard<std::mutex> l(p.mu);
      if (p.encoding || p.has_job) return;   // the next frame tries again
    }
    s_.encode_size = pending_encode_size_;
    s_.warp_edge_pct = pending_warp_edge_pct_;
    for (auto& p : eye_) {
      p.enc.reset();      // its hardware session is freed before the new one opens (EnsureEyePipeline)
      p.ready = false;
    }
    pipeline_retry_ms_ = 0;
    resize_pending_ = false;
  }
  // The eyes are followed for the sharp zone only while the picture is compressed.
  const uint32_t tracking = fovea_on_ && s_.Warp().on ? (s_.tracking | nlp::kTrackGaze) : (s_.tracking & ~nlp::kTrackGaze);
  if (tracking != s_.tracking) {
    s_.tracking = tracking;
    if (app_ready_ && app_) app_->Send(nlp::kTrackingRequest, &tracking, sizeof tracking);
  }
  Log("live settings: eye pipelines rebuilt at " + std::to_string(s_.EncodeSize()) + " px per eye");
  if (app_ready_) SendStreamConfig();
}

void StreamServer::EncoderThread(int e) {
  SetStreamingThread(THREAD_PRIORITY_HIGHEST, e == 0 ? L"NewLink encoder (left eye)" : L"NewLink encoder (right eye)");
  EyePipe& p = eye_[e];
  std::vector<uint8_t> out;
  while (running_) {
    uint32_t frame;
    TrackedPose pose;
    bool key, fovea;
    uint8_t fovea_xy[2];
    {
      std::unique_lock<std::mutex> l(p.mu);
      p.cv.wait(l, [&] { return p.has_job || !running_; });
      if (!running_) break;
      p.has_job = false;
      p.encoding = true;
      fovea = p.fovea;
      fovea_xy[0] = p.fovea_xy[0];
      fovea_xy[1] = p.fovea_xy[1];
      frame = p.frame;
      pose = p.pose;
      key = p.key;
    }
    // What NewLink wants (the adaptive bitrate, or the bitrate set), divided by what the encoder is known to overshoot.
    const int want_kbps = rate_kbps_ > 0 ? rate_kbps_.load() : s_.bitrate_kbps;
    const int give_kbps = p.calib.EncoderKbps(want_kbps);
    if (give_kbps != p.enc_kbps) {
      if (!p.enc->SetBitrate(give_kbps) && !bitrate_refused_.exchange(true))
        Log("encoder: " + p.enc->name() + " refused a bitrate change while encoding (adaptive bitrate and calibration have no effect)");
      p.enc_kbps = give_kbps;
    }
    auto t0 = std::chrono::steady_clock::now();
    ID3D11Texture2D* nv12 = nullptr;
    {
      std::lock_guard<std::mutex> g(gpu_mu_);
      if (s_.Warp().on || PcSharpen()) {
        const float fx = fovea ? nlp::FoveaCoord(fovea_xy[0]) : 0.5f, fy = fovea ? nlp::FoveaCoord(fovea_xy[1]) : 0.5f;
        if (PcSharpen()) DrawSharpen(p, fx, fy);
        if (s_.Warp().on) {
          if (fovea) DrawWarp(p, nlp::FoveaCoord(fovea_xy[0]), nlp::FoveaCoord(fovea_xy[1]));
          else DrawWarp(p, 0.5f, 0.5f);
        }
        nv12 = p.conv.Convert(p.warped.Get());
      } else {
        nv12 = p.conv.Convert(p.copy.Get());
      }
    }
    {
      // The eye image is read (the GPU runs the commands in order): SubmitFrame may draw the next frame into it.
      std::lock_guard<std::mutex> l(p.mu);
      p.copy_free = true;
    }
    p.cv.notify_all();
    if (ZoneQp(*p.enc)) {
      // The sharp zone in the encoded picture: the warp's 1:1 centre where the eyes look (as DrawWarp places it), else
      // the middle of the picture.
      const nlp::EdgeWarp w = s_.Warp();
      if (w.on) {
        const float cx = w.Align(fovea ? nlp::FoveaCoord(fovea_xy[0]) : 0.5f, s_.eye_size);
        const float cy = w.Align(fovea ? nlp::FoveaCoord(fovea_xy[1]) : 0.5f, s_.eye_size);
        p.enc->SetZone(w.Forward(cx - w.h, cx), w.Forward(cy - w.h, cy), w.Forward(cx + w.h, cx), w.Forward(cy + w.h, cy));
      } else {
        p.enc->SetZone(0.3f, 0.3f, 0.7f, 0.7f);
      }
    }
    bool ok = nv12 && p.enc->Encode(nv12, int64_t(frame) * 10'000'000 / s_.fps, key, out);
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (ok) SampleRate();
    if (ok && p.calib.Add(out.size(), p.enc_kbps, key, s_.fps) &&
        std::fabs(p.calib.gain() - p.calib_logged) > 0.1f * p.calib_logged) {
      p.calib_logged = p.calib.gain();
      char b[200];
      if (p.calib.gain() > 1.0f)
        std::snprintf(b, sizeof b, "encoder: %s eye makes %.1fx the bitrate it is given; it now gets %d kb/s for %d", e ? "right" : "left",
                      p.calib.gain(), p.calib.EncoderKbps(want_kbps), want_kbps);
      else
        std::snprintf(b, sizeof b, "encoder: %s eye makes the bitrate it is given again", e ? "right" : "left");
      Log(b);
    }
    if (ok) {
      nlp::VideoHeader vh{};
      vh.eye = uint8_t(e);
      vh.flags = uint8_t((key ? 1 : 0) | (fovea ? nlp::kVideoFovea : 0));
      if (fovea) vh.reserved = uint16_t(fovea_xy[0] | (fovea_xy[1] << 8));
      vh.frame = frame;
      vh.pose[0] = pose.q[0]; vh.pose[1] = pose.q[1]; vh.pose[2] = pose.q[2]; vh.pose[3] = pose.q[3];
      vh.pose[4] = pose.p[0]; vh.pose[5] = pose.p[1]; vh.pose[6] = pose.p[2];
      vh.pose_time = pose.timestamp_ns;
      if (app_) app_->SendVideo(vh, out.data(), out.size());
    } else {
      need_key_ = true;
    }
    {
      std::lock_guard<std::mutex> l(p.mu);
      p.encoding = false;
      if (e == 0) { enc_sum_ += ms; enc_n_++; bytes_ += out.size(); }
    }
    if (e == 0 && ok) {
      std::lock_guard<std::mutex> ll(live_mu_);
      live_.encoded++;
      live_.enc_ms_sum += ms;
      live_.enc_ms_max = std::max(live_.enc_ms_max, ms);
      live_.bytes += out.size();
    }
    p.cv.notify_all();
    if (e == 0 && NowMs() - last_stats_ms_ > 10000) {
      if (enc_n_) {
        bool adaptive;
        float queue_ms;
        {
          std::lock_guard<std::mutex> rl(rate_mu_);
          adaptive = rate_.enabled();
          queue_ms = rate_.standing_ms();
        }
        char calib_note[96] = "";
        if (p.calib.gain() > 1.0f)
          std::snprintf(calib_note, sizeof calib_note, ", encoder given %d (it makes %.1fx)", p.enc_kbps, p.calib.gain());
        // Filler the encoder added to keep its constant bitrate, dropped before sending (StripNals).
        char filler_note[64] = "";
        const size_t filler = p.enc->TakeDroppedBytes();
        if (filler > 0)
          std::snprintf(filler_note, sizeof filler_note, ", %.1f Mb/s of filler dropped", filler * 8.0 / 1e6 / ((NowMs() - last_stats_ms_) / 1000.0));
        char b[460];
        std::snprintf(b, sizeof b, "video: %d frames in 10 s, encode %.1f ms per eye, %.1f Mb/s per eye%s, %d waited for the encoder, %d left out (encoder busy), "
                      "%d left out (network); bitrate %d kb/s per eye%s%s, queue %.0f ms, RTT %.1f ms (min %.1f)",
                      enc_n_, enc_sum_ / enc_n_, bytes_ * 8.0 / 1e6 / ((NowMs() - last_stats_ms_) / 1000.0), filler_note,
                      queued_frames_.exchange(0) / 2, busy_skips_.exchange(0), rate_skips_.exchange(0), want_kbps, adaptive ? " (adaptive)" : "", calib_note,
                      queue_ms, rate_rtt_us_ / 1000.0, rate_min_rtt_us_ / 1000.0);
        Log(b);
        std::string fovea_line;
        {
          std::lock_guard<std::mutex> tl(track_mu_);
          if (s_.Warp().on && fovea_on_ && NowMs() - gaze_ms_ < 500) {
            char f[160];
            std::snprintf(f, sizeof f, "foveated encoding: the centre zone follows the eyes, %d moves in 10 s, left eye's at %.2f %.2f%s",
                          fovea_moves_, fovea_[0][0], fovea_[0][1], NowMs() - gaze_valid_ms_ > 500 ? " (eyes not tracked)" : "");
            fovea_line = f;
          }
          fovea_moves_ = 0;
        }
        if (!fovea_line.empty()) Log(fovea_line);
      }
      last_stats_ms_ = NowMs();
      enc_sum_ = 0;
      enc_n_ = 0;
      bytes_ = 0;
    }
  }
}

// Foveated encoding: where the centre zone of each eye's picture goes for a frame rendered at `render`. The eyes'
// direction at that pose's time (or the latest) is projected into each eye's picture with the projection SteamVR
// renders with. The zone stays where it is while the eyes look around inside it (they never hold still, and a moving
// zone warps the whole picture, which costs bits), and jumps when they look elsewhere; it waits half a second before
// going back to the middle when the eyes are lost (a blink), and goes there when the headset sends no gaze at all,
// as headsets without eye tracking do.
void StreamServer::FoveaFor(const TrackedPose& render, uint8_t out[2][2], bool* moved) {
  constexpr float kJump = 0.02f;   // smoothed gaze this far from the zone's position (of the picture) moves it
  const nlp::EdgeWarp w = s_.Warp();
  std::lock_guard<std::mutex> l(track_mu_);
  const int64_t now = NowMs();
  *moved = false;
  if (!fovea_on_ || now - gaze_ms_ > 500) {   // off, or no gaze messages (no eye tracking, older headset app)
    for (int e = 0; e < 2; e++) fovea_[e][0] = fovea_[e][1] = 0.5f;
    for (int e = 0; e < 2; e++) out[e][0] = out[e][1] = 128;
    return;
  }
  *moved = true;   // the headset reads this frame's zone from its header from now on
  const nlp::Gaze* g = nullptr;
  for (auto& s : gaze_)
    if (s.time == render.timestamp_ns && (s.flags & 1)) g = &s;
  if (!g) {
    const nlp::Gaze& last = gaze_[(gaze_pos_ + gaze_.size() - 1) % gaze_.size()];
    if (last.flags & 1) g = &last;
  }
  float target[2][2];
  bool have = false;
  if (g && g->dir[2] < -0.1f) {   // ahead of the head
    const float tx = g->dir[0] / -g->dir[2], ty = g->dir[1] / -g->dir[2];
    for (int e = 0; e < 2; e++) {
      const Fov& f = render_fov_set_ ? render_fov_[e] : fov_[e];
      if (f.right - f.left <= 0 || f.up - f.down <= 0) continue;
      target[e][0] = w.ClampCenter((tx - f.left) / (f.right - f.left));
      target[e][1] = w.ClampCenter((f.up - ty) / (f.up - f.down));   // picture row 0 is the top
      have = true;
    }
  }
  if (!have && now - gaze_valid_ms_ > 500)
    for (int e = 0; e < 2; e++) target[e][0] = target[e][1] = 0.5f;
  else if (!have)
    for (int e = 0; e < 2; e++) { target[e][0] = fovea_[e][0]; target[e][1] = fovea_[e][1]; }
  // The eye tracker's jitter is smoothed out (a quarter of the way per frame, about 30 ms at 90 Hz) so the zone does
  // not move with it: each move shifts the compressed borders, which the encoder must then code again. A real eye
  // movement (8 % of the picture or more) is followed at once.
  for (int e = 0; e < 2; e++)
    for (int a = 0; a < 2; a++) {
      float& g = gaze_smooth_[e][a];
      g = std::fabs(target[e][a] - g) > 0.08f || !have ? target[e][a] : g + (target[e][a] - g) * 0.25f;
    }
  // Both eyes move together, when either is far enough from where its zone is.
  float off = 0;
  for (int e = 0; e < 2; e++)
    for (int a = 0; a < 2; a++) off = std::max(off, std::fabs(gaze_smooth_[e][a] - fovea_[e][a]));
  if (off > kJump || (!have && off > 0)) {
    for (int e = 0; e < 2; e++)
      for (int a = 0; a < 2; a++) fovea_[e][a] = nlp::FoveaCoord(uint8_t(std::lround(gaze_smooth_[e][a] * 255)));
    fovea_moves_++;
  }
  for (int e = 0; e < 2; e++)
    for (int a = 0; a < 2; a++) out[e][a] = uint8_t(std::lround(fovea_[e][a] * 255));
}

void StreamServer::SampleRate() {
  TcpSample q;
  if (app_) q = app_->SampleQueue();
  if (!q.ok) return;
  std::lock_guard<std::mutex> l(rate_mu_);
  if (q.written < rate_written_ || rate_written_ == 0) {   // a new connection: start again from the set bitrate
    const bool on = rate_.enabled();
    rate_.Reset(s_.bitrate_kbps, SteadyMs());
    rate_.set_enabled(on);
    rate_kbps_ = rate_.kbps();
    rate_skip_ = false;
  }
  rate_written_ = std::max<uint64_t>(q.written, 1);
  rate_rtt_us_ = q.rtt_us;
  rate_min_rtt_us_ = q.min_rtt_us;
  const int before = rate_.kbps();
  if (rate_.OnSample(q.unacked, q.written, SteadyMs())) {
    rate_kbps_ = rate_.kbps();
    // Each decrease is logged (at most every 2 s), and the return to the set bitrate.
    if (rate_.kbps() < before && NowMs() - rate_log_ms_ >= 2000) {
      rate_log_ms_ = NowMs();
      rate_low_logged_ = true;
      char b[200];
      std::snprintf(b, sizeof b, "network slower than the video: bitrate %d kb/s per eye (set %d), queue %.0f ms, RTT %.1f ms",
                    rate_.kbps(), rate_.max_kbps(), rate_.standing_ms(), q.rtt_us / 1000.0);
      Log(b);
    } else if (rate_low_logged_ && rate_.kbps() == rate_.max_kbps()) {
      rate_low_logged_ = false;
      Log("network keeps up again: bitrate back to " + std::to_string(rate_.max_kbps()) + " kb/s per eye");
    }
  }
  rate_skip_ = rate_.skip();
}

}  // namespace newlink
