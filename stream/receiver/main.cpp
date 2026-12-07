// newlink_receiver: plays a NewLink stream on a second PC's own VR headset, through that PC's OpenXR runtime
// (SteamVR's, or any other PC runtime). The sending PC runs SteamVR with NewLink's driver as usual; to it, the
// receiver is one more NewLink headset: it speaks the headset app's protocols (nl_control.h for pairing and starting
// SteamVR, nl_protocol.h for the stream), sends its headset and controller poses, and shows the pictures it gets with
// the pose they were rendered for, so the receiving runtime reprojects them to the head's latest position.
//
//   newlink_receiver.exe [--pc <name>] [--name <reported name>] [--audio <output device> | off] [--no-launch]
//
// Console commands: a number picks a PC of the list, "list" shows the PCs heard, "steamvr" asks the PC to start
// SteamVR, "quit" ends. Data (pairing keys, last PC, log) is kept in %LOCALAPPDATA%\NewLink\Receiver.
// SPDX-License-Identifier: GPL-3.0-or-later
#include "sock.h"

#include <windows.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <shlobj.h>
#include <wrl/client.h>

#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <algorithm>
#include <cctype>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../src/audio.h"
#include "../src/nl_control.h"
#include "../src/nl_protocol.h"
#include "control.h"
#include "decoder.h"
#include "net.h"
#include "pairing.h"
#include "video_shader.h"

using Microsoft::WRL::ComPtr;

namespace {

// ---------------------------------------------------------------------------------------------------------------
// Log: console and %LOCALAPPDATA%\NewLink\Receiver\receiver.log

std::mutex g_log_mu;
FILE* g_log_file = nullptr;

void Log(const std::string& s) {
  std::lock_guard<std::mutex> l(g_log_mu);
  SYSTEMTIME t;
  GetLocalTime(&t);
  char ts[16];
  std::snprintf(ts, sizeof ts, "%02d:%02d:%02d", t.wHour, t.wMinute, t.wSecond);
  std::printf("[%s] %s\n", ts, s.c_str());
  std::fflush(stdout);
  if (g_log_file) {
    std::fprintf(g_log_file, "[%s] %s\n", ts, s.c_str());
    std::fflush(g_log_file);
  }
}

void Logf(const char* fmt, ...) {
  char b[512];
  va_list a;
  va_start(a, fmt);
  std::vsnprintf(b, sizeof b, fmt, a);
  va_end(a);
  Log(b);
}

int64_t SteadyNs() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::string DataDir() {
  PWSTR p = nullptr;
  std::string dir = ".";
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &p))) {
    char b[MAX_PATH * 3] = "";
    WideCharToMultiByte(CP_UTF8, 0, p, -1, b, sizeof b, nullptr, nullptr);
    dir = std::string(b) + "\\NewLink\\Receiver";
  }
  CoTaskMemFree(p);
  return dir;
}

std::string Hex(const uint8_t* p, size_t n) {
  static const char* d = "0123456789abcdef";
  std::string s;
  for (size_t i = 0; i < n; i++) { s += d[p[i] >> 4]; s += d[p[i] & 15]; }
  return s;
}

std::string Lower(std::string s) {
  for (auto& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

// ---------------------------------------------------------------------------------------------------------------
// Pose maths (OpenXR conventions: quaternion x y z w, metres)

XrQuaternionf Mul(const XrQuaternionf& a, const XrQuaternionf& b) {
  return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
          a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
XrVector3f Rotate(const XrQuaternionf& q, const XrVector3f& v) {
  const XrQuaternionf p{v.x, v.y, v.z, 0}, c{-q.x, -q.y, -q.z, q.w};
  const XrQuaternionf r = Mul(Mul(q, p), c);
  return {r.x, r.y, r.z};
}
void PutPose(float* out, const XrPosef& p) {
  out[0] = p.orientation.x; out[1] = p.orientation.y; out[2] = p.orientation.z; out[3] = p.orientation.w;
  out[4] = p.position.x; out[5] = p.position.y; out[6] = p.position.z;
}
XrPosef GetPose(const float* in) {
  XrPosef p{{in[0], in[1], in[2], in[3]}, {in[4], in[5], in[6]}};
  if (p.orientation.x == 0 && p.orientation.y == 0 && p.orientation.z == 0 && p.orientation.w == 0) p.orientation.w = 1;
  return p;
}


// ---------------------------------------------------------------------------------------------------------------

struct Options {
  std::string pc;          // --pc: connect to the PC whose name contains this
  std::string name;        // --name: the name the sending PC shows
  std::string audio = "*"; // --audio: output device (part of its name), "*" the default one, "off"
  bool launch = true;      // ask the PC to start SteamVR once paired
};

std::atomic<bool> g_quit{false};

BOOL WINAPI OnConsoleCtrl(DWORD) {
  g_quit = true;
  return TRUE;
}

class Receiver {
 public:
  explicit Receiver(Options o) : opt_(std::move(o)) {}
  int Run();

 private:
  struct Swapchain {
    XrSwapchain handle = XR_NULL_HANDLE;
    int width = 0, height = 0;
    std::vector<ComPtr<ID3D11RenderTargetView>> rtv;
  };

  bool InitXr();
  bool InitD3d();
  bool InitSession();
  void InitActions();
  void SuggestBindings();
  bool InitShaders();
  bool MakeSwapchains(int w, int h);
  void DestroySwapchains();
  void PollEvents();
  void Frame();
  void ApplyPendingConfig();
  void SendInfoIfChanged(XrTime t);
  void SendTracking(const XrFrameState& fs);
  void ApplyHaptics();
  bool UpdateVideo(const XrFrameState& fs);
  void SendStats(const XrFrameState& fs);
  void OnMessage(uint8_t type, const uint8_t* data, size_t size);
  void ConsoleTick();
  void ConsoleCommand(const std::string& line);
  void SetCapabilities();
  bool XrOk(XrResult r, const char* what) {
    if (XR_SUCCEEDED(r)) return true;
    char b[XR_MAX_RESULT_STRING_SIZE] = "";
    if (instance_) xrResultToString(instance_, r, b);
    Logf("OpenXR: %s failed: %s (%d)", what, b, int(r));
    return false;
  }

  Options opt_;
  nlr::Pairing pairing_;
  nlr::Control control_;
  nlr::StreamNet net_;
  newlink::AudioPlayback audio_;
  std::string name_;

  // OpenXR
  XrInstance instance_ = XR_NULL_HANDLE;
  XrSystemId system_ = XR_NULL_SYSTEM_ID;
  XrSession session_ = XR_NULL_HANDLE;
  XrSessionState state_ = XR_SESSION_STATE_UNKNOWN;
  std::atomic<bool> running_{false};
  // Watchdog: the frame loop's step and when it last finished a frame (the log says where it stops).
  std::atomic<const char*> step_{"start"};
  std::atomic<int64_t> frame_done_ns_{0};
  XrSpace base_space_ = XR_NULL_HANDLE, view_space_ = XR_NULL_HANDLE;
  std::string runtime_name_, system_name_;
  XrVersion runtime_version_ = 0;
  uint32_t vendor_id_ = 0;
  uint32_t rec_width_ = 0, rec_height_ = 0;
  float refresh_hz_ = 90;
  Swapchain swapchains_[2];
  int64_t swapchain_format_ = 0;
  bool srgb_target_ = false;
  // Controllers
  XrActionSet action_set_ = XR_NULL_HANDLE;
  XrPath hand_path_[2] = {};
  XrAction a_grip_ = XR_NULL_HANDLE, a_aim_ = XR_NULL_HANDLE, a_trigger_ = XR_NULL_HANDLE, a_squeeze_ = XR_NULL_HANDLE,
           a_stick_ = XR_NULL_HANDLE, a_stick_click_ = XR_NULL_HANDLE, a_stick_touch_ = XR_NULL_HANDLE,
           a_trigger_touch_ = XR_NULL_HANDLE, a_btn_a_ = XR_NULL_HANDLE, a_btn_b_ = XR_NULL_HANDLE,
           a_menu_ = XR_NULL_HANDLE, a_haptic_ = XR_NULL_HANDLE;
  XrSpace grip_space_[2] = {}, aim_space_[2] = {};

  // D3D11
  ComPtr<ID3D11Device> device_;
  ComPtr<ID3D11DeviceContext> context_;
  ComPtr<IMFDXGIDeviceManager> mf_manager_;
  UINT mf_token_ = 0;
  ComPtr<ID3D11VertexShader> vs_;
  ComPtr<ID3D11PixelShader> ps_;
  ComPtr<ID3D11SamplerState> sampler_;
  ComPtr<ID3D11Buffer> params_;
  ComPtr<ID3D11RasterizerState> raster_;

  // Stream
  std::mutex cfg_mu_;
  bool cfg_pending_ = false;
  nlp::StreamConfig pending_cfg_{};
  nlp::StreamConfig cfg_{};
  nlp::EdgeWarp warp_;
  std::mutex dec_mu_;
  nlr::VideoDecoder decoders_[2];
  bool video_ready_ = false;
  std::atomic<int64_t> last_key_request_ns_{0};
  std::atomic<bool> info_sent_{false};
  nlp::HeadsetInfo sent_info_{};
  float eye_offset_[2][3] = {};
  XrFovf eye_fov_[2] = {};
  std::mutex haptic_mu_;
  std::vector<nlp::Haptics> haptics_;
  // The picture shown: frame number, pose, and whether a layer can be submitted.
  bool have_picture_ = false;
  uint32_t shown_frame_ = 0;
  XrPosef shown_pose_{{0, 0, 0, 1}, {0, 0, 0}};
  // Pose prediction (as the headset app): the tracking sent is for the display time plus the measured latency.
  struct Sent { int64_t target = 0, display = 0; };
  Sent sent_[256];
  uint32_t sent_pos_ = 0;
  int64_t latency_ns_ = 0, horizon_ns_ = 0;
  // Statistics
  std::atomic<uint32_t> frames_received_{0};
  uint32_t frames_shown_ = 0, last_decoded_ = 0, last_decoded_left_ = 0;
  uint64_t last_decode_ns_ = 0, last_bytes_ = 0;
  std::vector<float> slacks_;
  double slack_sum_ = 0, slack_min_ = 1e9;
  int64_t last_stats_ns_ = 0;
  float stat_mbps_ = 0, stat_decode_ms_ = 0, stat_fps_ = 0, stat_slack_ = 0;
  uint32_t stat_received_ = 0, stat_replaced_ = 0;

  // Console
  std::mutex console_mu_;
  std::vector<std::string> console_lines_;
  std::vector<nlr::Control::Pc> listed_;
  std::string listed_key_;
  uint32_t seen_session_ = 0;
  std::string shown_code_;
  bool told_waiting_ = false;
  int64_t last_console_ns_ = 0;
};

// ---------------------------------------------------------------------------------------------------------------

int Receiver::Run() {
  pairing_.Init(DataDir());
  if (!InitXr() || !InitD3d() || !InitSession() || !InitShaders()) return 1;
  InitActions();
  name_ = opt_.name.empty() ? system_name_ : opt_.name;
  if (name_.size() > 31) name_.resize(31);
  Logf("receiver id %s, shown to the sending PC as \"%s\"", Hex(pairing_.id().data(), 16).c_str(), name_.c_str());
  const uint32_t codecs = nlr::AvailableCodecs();
  Logf("decoders: %s%s", codecs & (1u << nlp::kHevc) ? "HEVC " : "", codecs & (1u << nlp::kH264) ? "H.264" : "");
  if (!(codecs & (1u << nlp::kHevc)))
    Log("no HEVC decoder on this PC: choose H.264 in NewLink on the sending PC, or install Microsoft's HEVC Video Extensions");
  if (opt_.audio != "off") audio_.Start(opt_.audio, Log);
  control_.Start(&pairing_, name_, Log);
  SetCapabilities();
  net_.Start(&pairing_, name_, [this](uint8_t t, const uint8_t* d, size_t n) { OnMessage(t, d, n); },
             [this](bool on) {
               if (on) {
                 info_sent_ = false;
               } else {
                 std::lock_guard<std::mutex> l(cfg_mu_);
                 cfg_pending_ = true;           // stops the decoders
                 pending_cfg_ = nlp::StreamConfig{};
               }
             },
             Log);
  std::thread([this] {
    std::string line;
    while (!g_quit && std::getline(std::cin, line)) {
      std::lock_guard<std::mutex> l(console_mu_);
      console_lines_.push_back(line);
    }
  }).detach();
  Log("type a number to pick a PC, \"list\", \"steamvr\" or \"quit\"");
  std::thread([this] {
    bool stuck = false;
    while (!g_quit) {
      Sleep(500);
      const int64_t idle = SteadyNs() - frame_done_ns_;
      if (running_ && frame_done_ns_ && idle > 3000000000LL) {
        if (!stuck) Logf("frame loop: no frame for %.1f s (in %s)", double(idle) / 1e9, step_.load());
        stuck = true;
      } else if (stuck && idle < 1000000000LL) {
        Log("frame loop: running again");
        stuck = false;
      }
    }
  }).detach();

  while (!g_quit) {
    PollEvents();
    ConsoleTick();
    if (g_quit) break;
    if (!running_) {
      Sleep(20);
      continue;
    }
    Frame();
  }
  if (session_ && running_) {
    xrRequestExitSession(session_);
    for (int i = 0; i < 100 && running_; i++) { PollEvents(); Sleep(10); }
  }
  net_.Stop();
  control_.Stop();
  audio_.Stop();
  {
    std::lock_guard<std::mutex> l(dec_mu_);
    for (auto& d : decoders_) d.Stop();
  }
  DestroySwapchains();
  if (session_) xrDestroySession(session_);
  if (instance_) xrDestroyInstance(instance_);
  return 0;
}

bool Receiver::InitXr() {
  uint32_t n = 0;
  xrEnumerateInstanceExtensionProperties(nullptr, 0, &n, nullptr);
  std::vector<XrExtensionProperties> exts(n, {XR_TYPE_EXTENSION_PROPERTIES});
  xrEnumerateInstanceExtensionProperties(nullptr, n, &n, exts.data());
  bool d3d11 = false;
  for (auto& e : exts)
    if (!std::strcmp(e.extensionName, XR_KHR_D3D11_ENABLE_EXTENSION_NAME)) d3d11 = true;
  if (!d3d11) {
    Log("OpenXR: no runtime with Direct3D 11 found. Start SteamVR and set it as the OpenXR runtime "
        "(SteamVR settings, OpenXR, \"Set SteamVR as OpenXR runtime\").");
    return false;
  }
  const char* enabled[] = {XR_KHR_D3D11_ENABLE_EXTENSION_NAME};
  XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
  std::strcpy(ci.applicationInfo.applicationName, "NewLink Receiver");
  ci.applicationInfo.applicationVersion = 1;
  std::strcpy(ci.applicationInfo.engineName, "NewLink");
  ci.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
  ci.enabledExtensionCount = 1;
  ci.enabledExtensionNames = enabled;
  if (!XrOk(xrCreateInstance(&ci, &instance_), "xrCreateInstance")) return false;
  XrInstanceProperties ip{XR_TYPE_INSTANCE_PROPERTIES};
  xrGetInstanceProperties(instance_, &ip);
  runtime_name_ = ip.runtimeName;
  runtime_version_ = ip.runtimeVersion;
  XrSystemGetInfo si{XR_TYPE_SYSTEM_GET_INFO};
  si.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
  for (int tries = 0;; tries++) {
    XrResult r = xrGetSystem(instance_, &si, &system_);
    if (XR_SUCCEEDED(r)) break;
    if (r != XR_ERROR_FORM_FACTOR_UNAVAILABLE || g_quit) return XrOk(r, "xrGetSystem");
    if (tries == 0) Log("OpenXR: waiting for the headset (is it connected and on?)");
    Sleep(1000);
  }
  XrSystemProperties sp{XR_TYPE_SYSTEM_PROPERTIES};
  xrGetSystemProperties(instance_, system_, &sp);
  system_name_ = sp.systemName;
  vendor_id_ = sp.vendorId;
  uint32_t vn = 0;
  xrEnumerateViewConfigurationViews(instance_, system_, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &vn, nullptr);
  std::vector<XrViewConfigurationView> views(vn, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
  xrEnumerateViewConfigurationViews(instance_, system_, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, vn, &vn, views.data());
  if (vn >= 2) {
    rec_width_ = views[0].recommendedImageRectWidth;
    rec_height_ = views[0].recommendedImageRectHeight;
  }
  Logf("OpenXR: %s %u.%u.%u, %s, %ux%u per eye", runtime_name_.c_str(), XR_VERSION_MAJOR(runtime_version_),
       XR_VERSION_MINOR(runtime_version_), XR_VERSION_PATCH(runtime_version_), system_name_.c_str(), rec_width_,
       rec_height_);
  return true;
}

bool Receiver::InitD3d() {
  PFN_xrGetD3D11GraphicsRequirementsKHR req_fn = nullptr;
  xrGetInstanceProcAddr(instance_, "xrGetD3D11GraphicsRequirementsKHR", reinterpret_cast<PFN_xrVoidFunction*>(&req_fn));
  XrGraphicsRequirementsD3D11KHR req{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR};
  if (!req_fn || !XrOk(req_fn(instance_, system_, &req), "xrGetD3D11GraphicsRequirementsKHR")) return false;
  // The adapter the headset is on.
  ComPtr<IDXGIFactory1> f;
  ComPtr<IDXGIAdapter1> adapter, a;
  CreateDXGIFactory1(IID_PPV_ARGS(&f));
  for (UINT i = 0; f && f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; i++, a.Reset()) {
    DXGI_ADAPTER_DESC1 d;
    a->GetDesc1(&d);
    if (std::memcmp(&d.AdapterLuid, &req.adapterLuid, sizeof d.AdapterLuid) == 0) {
      adapter = a;
      char n8[256] = "";
      WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, n8, sizeof n8, nullptr, nullptr);
      Logf("GPU: %s", n8);
      break;
    }
  }
  const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
  HRESULT hr = D3D11CreateDevice(adapter.Get(), adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                 D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, levels, 2,
                                 D3D11_SDK_VERSION, &device_, nullptr, &context_);
  if (FAILED(hr)) { Logf("D3D11CreateDevice failed (0x%08lx)", static_cast<unsigned long>(hr)); return false; }
  // The decoder threads, the runtime and the frame loop share the immediate context.
  ComPtr<ID3D11Multithread> mt;
  if (SUCCEEDED(context_.As(&mt))) mt->SetMultithreadProtected(TRUE);
  if (FAILED(hr = MFCreateDXGIDeviceManager(&mf_token_, &mf_manager_)) ||
      FAILED(hr = mf_manager_->ResetDevice(device_.Get(), mf_token_))) {
    Logf("Media Foundation device manager failed (0x%08lx)", static_cast<unsigned long>(hr));
    return false;
  }
  return true;
}

bool Receiver::InitSession() {
  XrGraphicsBindingD3D11KHR gb{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR};
  gb.device = device_.Get();
  XrSessionCreateInfo ci{XR_TYPE_SESSION_CREATE_INFO};
  ci.next = &gb;
  ci.systemId = system_;
  if (!XrOk(xrCreateSession(instance_, &ci, &session_), "xrCreateSession")) return false;
  // Stage space (the room, floor at y = 0), as the headset app; local space where the runtime has none.
  uint32_t n = 0;
  xrEnumerateReferenceSpaces(session_, 0, &n, nullptr);
  std::vector<XrReferenceSpaceType> types(n);
  xrEnumerateReferenceSpaces(session_, n, &n, types.data());
  const bool stage = std::find(types.begin(), types.end(), XR_REFERENCE_SPACE_TYPE_STAGE) != types.end();
  XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
  rs.poseInReferenceSpace.orientation.w = 1;
  rs.referenceSpaceType = stage ? XR_REFERENCE_SPACE_TYPE_STAGE : XR_REFERENCE_SPACE_TYPE_LOCAL;
  if (!XrOk(xrCreateReferenceSpace(session_, &rs, &base_space_), "base space")) return false;
  rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
  if (!XrOk(xrCreateReferenceSpace(session_, &rs, &view_space_), "view space")) return false;
  if (!stage) Log("OpenXR: no stage space, local space used (the floor height may be off)");
  // Swapchain format: sRGB (the picture holds sRGB values; the shader writes linear ones, the GPU encodes them).
  uint32_t fn = 0;
  xrEnumerateSwapchainFormats(session_, 0, &fn, nullptr);
  std::vector<int64_t> formats(fn);
  xrEnumerateSwapchainFormats(session_, fn, &fn, formats.data());
  for (int64_t want : {int64_t(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB), int64_t(DXGI_FORMAT_B8G8R8A8_UNORM_SRGB),
                       int64_t(DXGI_FORMAT_R8G8B8A8_UNORM), int64_t(DXGI_FORMAT_B8G8R8A8_UNORM)})
    if (!swapchain_format_ && std::find(formats.begin(), formats.end(), want) != formats.end()) swapchain_format_ = want;
  if (!swapchain_format_) { Log("OpenXR: no usable swapchain format"); return false; }
  srgb_target_ = swapchain_format_ == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || swapchain_format_ == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
  return true;
}

bool Receiver::InitShaders() {
  ComPtr<ID3DBlob> vs, ps, err;
  HRESULT hr = D3DCompile(nlr::kVideoShaders, std::strlen(nlr::kVideoShaders), "receiver", nullptr, nullptr, "VS", "vs_5_0", 0, 0, &vs, &err);
  if (SUCCEEDED(hr)) hr = D3DCompile(nlr::kVideoShaders, std::strlen(nlr::kVideoShaders), "receiver", nullptr, nullptr, "PS", "ps_5_0",
                                     D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &ps, &err);
  if (FAILED(hr)) {
    Logf("shader: %s", err ? static_cast<const char*>(err->GetBufferPointer()) : "D3DCompile failed");
    return false;
  }
  device_->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &vs_);
  device_->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &ps_);
  D3D11_SAMPLER_DESC sd{};
  sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
  sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  sd.MaxLOD = D3D11_FLOAT32_MAX;
  device_->CreateSamplerState(&sd, &sampler_);
  D3D11_BUFFER_DESC bd{};
  bd.ByteWidth = sizeof(nlr::VideoParams);
  bd.Usage = D3D11_USAGE_DEFAULT;
  bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  device_->CreateBuffer(&bd, nullptr, &params_);
  D3D11_RASTERIZER_DESC rd{};
  rd.FillMode = D3D11_FILL_SOLID;
  rd.CullMode = D3D11_CULL_NONE;
  device_->CreateRasterizerState(&rd, &raster_);
  return vs_ && ps_ && sampler_ && params_ && raster_;
}

// ---------------------------------------------------------------------------------------------------------------
// Controllers: the headset app's actions, with bindings for the PC controllers. Every profile maps to the Touch-like
// layout of nl_protocol.h ControllerState (A/B or X/Y, menu on the left, stick, trigger, grip).

void Receiver::InitActions() {
  XrActionSetCreateInfo asi{XR_TYPE_ACTION_SET_CREATE_INFO};
  std::strcpy(asi.actionSetName, "newlink");
  std::strcpy(asi.localizedActionSetName, "NewLink");
  if (!XrOk(xrCreateActionSet(instance_, &asi, &action_set_), "xrCreateActionSet")) return;
  xrStringToPath(instance_, "/user/hand/left", &hand_path_[0]);
  xrStringToPath(instance_, "/user/hand/right", &hand_path_[1]);
  auto make = [&](XrAction* a, const char* name, const char* shown, XrActionType type) {
    XrActionCreateInfo ai{XR_TYPE_ACTION_CREATE_INFO};
    ai.actionType = type;
    std::strcpy(ai.actionName, name);
    std::strcpy(ai.localizedActionName, shown);
    ai.countSubactionPaths = 2;
    ai.subactionPaths = hand_path_;
    XrOk(xrCreateAction(action_set_, &ai, a), name);
  };
  make(&a_grip_, "grip_pose", "Grip pose", XR_ACTION_TYPE_POSE_INPUT);
  make(&a_aim_, "aim_pose", "Aim pose", XR_ACTION_TYPE_POSE_INPUT);
  make(&a_trigger_, "trigger", "Trigger", XR_ACTION_TYPE_FLOAT_INPUT);
  make(&a_squeeze_, "squeeze", "Grip", XR_ACTION_TYPE_FLOAT_INPUT);
  make(&a_stick_, "stick", "Thumbstick", XR_ACTION_TYPE_VECTOR2F_INPUT);
  make(&a_stick_click_, "stick_click", "Thumbstick click", XR_ACTION_TYPE_BOOLEAN_INPUT);
  make(&a_stick_touch_, "stick_touch", "Thumbstick touch", XR_ACTION_TYPE_BOOLEAN_INPUT);
  make(&a_trigger_touch_, "trigger_touch", "Trigger touch", XR_ACTION_TYPE_BOOLEAN_INPUT);
  make(&a_btn_a_, "button_a", "A / X", XR_ACTION_TYPE_BOOLEAN_INPUT);
  make(&a_btn_b_, "button_b", "B / Y", XR_ACTION_TYPE_BOOLEAN_INPUT);
  make(&a_menu_, "menu", "Menu", XR_ACTION_TYPE_BOOLEAN_INPUT);
  make(&a_haptic_, "haptic", "Vibration", XR_ACTION_TYPE_VIBRATION_OUTPUT);
  SuggestBindings();
  for (int h = 0; h < 2; h++) {
    XrActionSpaceCreateInfo sc{XR_TYPE_ACTION_SPACE_CREATE_INFO};
    sc.subactionPath = hand_path_[h];
    sc.poseInActionSpace.orientation.w = 1;
    sc.action = a_grip_;
    xrCreateActionSpace(session_, &sc, &grip_space_[h]);
    sc.action = a_aim_;
    xrCreateActionSpace(session_, &sc, &aim_space_[h]);
  }
  XrSessionActionSetsAttachInfo ai{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
  ai.countActionSets = 1;
  ai.actionSets = &action_set_;
  XrOk(xrAttachSessionActionSets(session_, &ai), "xrAttachSessionActionSets");
}

void Receiver::SuggestBindings() {
  struct B { XrAction* action; const char* left; const char* right; };   // input paths under /user/hand/<side>
  struct Profile { const char* path; std::vector<B> binds; };
  const std::vector<Profile> profiles = {
      {"/interaction_profiles/oculus/touch_controller",
       {{&a_trigger_, "/input/trigger/value", "/input/trigger/value"},
        {&a_trigger_touch_, "/input/trigger/touch", "/input/trigger/touch"},
        {&a_squeeze_, "/input/squeeze/value", "/input/squeeze/value"},
        {&a_stick_, "/input/thumbstick", "/input/thumbstick"},
        {&a_stick_click_, "/input/thumbstick/click", "/input/thumbstick/click"},
        {&a_stick_touch_, "/input/thumbstick/touch", "/input/thumbstick/touch"},
        {&a_btn_a_, "/input/x/click", "/input/a/click"},
        {&a_btn_b_, "/input/y/click", "/input/b/click"},
        {&a_menu_, "/input/menu/click", nullptr}}},
      // Index: no menu button (system is the runtime's); a firm press on the left trackpad opens the game menu.
      {"/interaction_profiles/valve/index_controller",
       {{&a_trigger_, "/input/trigger/value", "/input/trigger/value"},
        {&a_trigger_touch_, "/input/trigger/touch", "/input/trigger/touch"},
        {&a_squeeze_, "/input/squeeze/value", "/input/squeeze/value"},
        {&a_stick_, "/input/thumbstick", "/input/thumbstick"},
        {&a_stick_click_, "/input/thumbstick/click", "/input/thumbstick/click"},
        {&a_stick_touch_, "/input/thumbstick/touch", "/input/thumbstick/touch"},
        {&a_btn_a_, "/input/a/click", "/input/a/click"},
        {&a_btn_b_, "/input/b/click", "/input/b/click"},
        {&a_menu_, "/input/trackpad/force", nullptr}}},
      // VIVE wands: the trackpad acts as the stick; menu on the left, B on the right.
      {"/interaction_profiles/htc/vive_controller",
       {{&a_trigger_, "/input/trigger/value", "/input/trigger/value"},
        {&a_squeeze_, "/input/squeeze/click", "/input/squeeze/click"},
        {&a_stick_, "/input/trackpad", "/input/trackpad"},
        {&a_stick_click_, "/input/trackpad/click", "/input/trackpad/click"},
        {&a_stick_touch_, "/input/trackpad/touch", "/input/trackpad/touch"},
        {&a_menu_, "/input/menu/click", nullptr},
        {&a_btn_b_, nullptr, "/input/menu/click"}}},
      // Windows Mixed Reality: trackpad click as A / X, menu on the left, B on the right.
      {"/interaction_profiles/microsoft/motion_controller",
       {{&a_trigger_, "/input/trigger/value", "/input/trigger/value"},
        {&a_squeeze_, "/input/squeeze/click", "/input/squeeze/click"},
        {&a_stick_, "/input/thumbstick", "/input/thumbstick"},
        {&a_stick_click_, "/input/thumbstick/click", "/input/thumbstick/click"},
        {&a_btn_a_, "/input/trackpad/click", "/input/trackpad/click"},
        {&a_menu_, "/input/menu/click", nullptr},
        {&a_btn_b_, nullptr, "/input/menu/click"}}},
      {"/interaction_profiles/khr/simple_controller",
       {{&a_trigger_, "/input/select/click", "/input/select/click"},
        {&a_menu_, "/input/menu/click", nullptr},
        {&a_btn_b_, nullptr, "/input/menu/click"}}},
  };
  for (const auto& p : profiles) {
    std::vector<XrActionSuggestedBinding> b;
    auto add = [&](XrAction a, int hand, const char* input) {
      if (!input) return;
      XrPath path;
      const std::string s = std::string(hand ? "/user/hand/right" : "/user/hand/left") + input;
      if (XR_SUCCEEDED(xrStringToPath(instance_, s.c_str(), &path))) b.push_back({a, path});
    };
    for (int h = 0; h < 2; h++) {
      add(a_grip_, h, "/input/grip/pose");
      add(a_aim_, h, "/input/aim/pose");
      add(a_haptic_, h, "/output/haptic");
      for (const auto& x : p.binds) add(*x.action, h, h ? x.right : x.left);
    }
    XrPath pp;
    xrStringToPath(instance_, p.path, &pp);
    XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    sb.interactionProfile = pp;
    sb.countSuggestedBindings = uint32_t(b.size());
    sb.suggestedBindings = b.data();
    XrOk(xrSuggestInteractionProfileBindings(instance_, &sb), p.path);
  }
}

// ---------------------------------------------------------------------------------------------------------------

bool Receiver::MakeSwapchains(int w, int h) {
  DestroySwapchains();
  for (int e = 0; e < 2; e++) {
    Swapchain& sc = swapchains_[e];
    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    ci.format = swapchain_format_;
    ci.sampleCount = 1;
    ci.width = uint32_t(w);
    ci.height = uint32_t(h);
    ci.faceCount = 1;
    ci.arraySize = 1;
    ci.mipCount = 1;
    if (!XrOk(xrCreateSwapchain(session_, &ci, &sc.handle), "xrCreateSwapchain")) return false;
    sc.width = w;
    sc.height = h;
    uint32_t n = 0;
    xrEnumerateSwapchainImages(sc.handle, 0, &n, nullptr);
    std::vector<XrSwapchainImageD3D11KHR> imgs(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
    xrEnumerateSwapchainImages(sc.handle, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(imgs.data()));
    for (auto& img : imgs) {
      D3D11_RENDER_TARGET_VIEW_DESC rd{};
      rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
      rd.Format = DXGI_FORMAT(swapchain_format_);
      ComPtr<ID3D11RenderTargetView> rtv;
      HRESULT hr = device_->CreateRenderTargetView(img.texture, &rd, &rtv);
      if (FAILED(hr)) { Logf("render target view failed (0x%08lx)", static_cast<unsigned long>(hr)); return false; }
      sc.rtv.push_back(rtv);
    }
  }
  return true;
}

void Receiver::DestroySwapchains() {
  for (auto& sc : swapchains_) {
    sc.rtv.clear();
    if (sc.handle) xrDestroySwapchain(sc.handle);
    sc = Swapchain{};
  }
  have_picture_ = false;
}

void Receiver::PollEvents() {
  XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
  while (instance_ && xrPollEvent(instance_, &ev) == XR_SUCCESS) {
    if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
      const auto& s = *reinterpret_cast<XrEventDataSessionStateChanged*>(&ev);
      state_ = s.state;
      static const char* kNames[] = {"unknown", "idle", "ready", "synchronized", "visible", "focused", "stopping",
                                     "loss pending", "exiting"};
      Logf("OpenXR: session %s", s.state >= 0 && s.state <= 8 ? kNames[s.state] : "?");
      if (state_ == XR_SESSION_STATE_READY) {
        XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
        bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        running_ = XrOk(xrBeginSession(session_, &bi), "xrBeginSession");
        if (running_) Log("OpenXR: session running");
      } else if (state_ == XR_SESSION_STATE_STOPPING) {
        xrEndSession(session_);
        running_ = false;
        Log("OpenXR: session stopped");
      } else if (state_ == XR_SESSION_STATE_EXITING || state_ == XR_SESSION_STATE_LOSS_PENDING) {
        Log("OpenXR: the runtime ended the session (SteamVR closed?)");
        running_ = false;
        g_quit = true;
      }
    } else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
      running_ = false;
      g_quit = true;
    }
    ev = XrEventDataBuffer{XR_TYPE_EVENT_DATA_BUFFER};
  }
}

// ---------------------------------------------------------------------------------------------------------------
// Stream messages (network thread)

void Receiver::OnMessage(uint8_t type, const uint8_t* data, size_t size) {
  switch (type) {
    case nlp::kStreamConfig: {
      if (size < offsetof(nlp::StreamConfig, fov)) break;
      nlp::StreamConfig c{};
      std::memcpy(&c, data, std::min(size, sizeof c));
      if (c.mode == nlp::kModeDesktop) {   // the desktop mode is for the headset app's window
        nlp::DesktopCommand dc{nlp::kDesktopQuit, 0};
        net_.Send(nlp::kDesktopCommand, &dc, sizeof dc);
        break;
      }
      std::lock_guard<std::mutex> l(cfg_mu_);
      pending_cfg_ = c;
      cfg_pending_ = true;
      break;
    }
    case nlp::kVideo: {
      if (size < sizeof(nlp::VideoHeader)) break;
      nlp::VideoHeader h;
      std::memcpy(&h, data, sizeof h);
      if (h.eye > 1) break;
      frames_received_++;
      std::lock_guard<std::mutex> l(dec_mu_);
      if (video_ready_ && !decoders_[h.eye].Submit(h, data + sizeof h, size - sizeof h)) {
        const int64_t now = SteadyNs();
        if (now - last_key_request_ns_ > 200000000) {
          last_key_request_ns_ = now;
          net_.Send(nlp::kKeyFrameRequest, nullptr, 0);
        }
      }
      break;
    }
    case nlp::kAudio:
      if (size >= sizeof(nlp::AudioHeader)) {
        nlp::AudioHeader h;
        std::memcpy(&h, data, sizeof h);
        const size_t frames = (size - sizeof h) / 4;
        if (h.channels == 2 && frames) audio_.Push(reinterpret_cast<const int16_t*>(data + sizeof h), frames);
      }
      break;
    case nlp::kHaptics:
      if (size >= sizeof(nlp::Haptics)) {
        nlp::Haptics hp;
        std::memcpy(&hp, data, sizeof hp);
        std::lock_guard<std::mutex> l(haptic_mu_);
        if (haptics_.size() < 64) haptics_.push_back(hp);
      }
      break;
    case nlp::kPing:
      if (size >= sizeof(nlp::Ping)) {
        nlp::Pong p{};
        std::memcpy(&p.pc_time_ns, data, 8);
        net_.Send(nlp::kPong, &p, sizeof p);
      }
      break;
    default:
      break;   // face, body, gaze and desktop requests: nothing to give on a PC headset
  }
}

void Receiver::ApplyPendingConfig() {
  nlp::StreamConfig c;
  {
    std::lock_guard<std::mutex> l(cfg_mu_);
    if (!cfg_pending_) return;
    cfg_pending_ = false;
    c = pending_cfg_;
  }
  std::lock_guard<std::mutex> l(dec_mu_);
  video_ready_ = false;
  for (auto& d : decoders_) d.Stop();
  have_picture_ = false;
  cfg_ = c;
  if (c.width == 0 || c.height == 0 || c.width > 8192 || c.height > 8192) return;
  // A picture smaller than the PC's render (output_size) is drawn at that size: expanded when its edges are
  // compressed, upscaled otherwise.
  const bool smaller = c.output_size > c.width && c.output_size <= 8192;
  warp_ = smaller ? nlp::EdgeWarp::Make(c.warp_center, c.warp_edge, float(c.width) / float(c.output_size)) : nlp::EdgeWarp{};
  const int out_w = smaller ? int(c.output_size) : int(c.width);
  const int out_h = smaller ? int(c.output_size) : int(c.height);
  Logf("stream: %s %ux%u per eye%s, %.0f fps, %u kb/s per eye", c.codec == nlp::kHevc ? "HEVC" : "H.264", c.width,
       c.height, warp_.on ? " (edges compressed)" : "", c.fps, c.bitrate_kbps);
  if (out_w != swapchains_[0].width || out_h != swapchains_[0].height) {
    if (!MakeSwapchains(out_w, out_h)) return;
    Logf("eye pictures: %dx%d", out_w, out_h);
  }
  auto key = [this] {
    const int64_t now = SteadyNs();
    if (now - last_key_request_ns_ > 200000000) {
      last_key_request_ns_ = now;
      net_.Send(nlp::kKeyFrameRequest, nullptr, 0);
    }
  };
  bool ok = true;
  for (auto& d : decoders_)
    ok = ok && d.Start(device_.Get(), mf_manager_.Get(), c.codec, int(c.width), int(c.height), Log, key);
  video_ready_ = ok;
  if (ok) net_.Send(nlp::kKeyFrameRequest, nullptr, 0);
  else for (auto& d : decoders_) d.Stop();
}

// ---------------------------------------------------------------------------------------------------------------
// Frame loop

void Receiver::Frame() {
  XrFrameWaitInfo wi{XR_TYPE_FRAME_WAIT_INFO};
  XrFrameState fs{XR_TYPE_FRAME_STATE};
  step_ = "xrWaitFrame";
  if (!XrOk(xrWaitFrame(session_, &wi, &fs), "xrWaitFrame")) { Sleep(10); return; }
  XrFrameBeginInfo bi{XR_TYPE_FRAME_BEGIN_INFO};
  step_ = "xrBeginFrame";
  if (!XrOk(xrBeginFrame(session_, &bi), "xrBeginFrame")) return;
  // The display's rate. Runtimes stretch the frame period while the app is throttled (headset not worn, a dashboard
  // over it): those periods are not the display's, and resending HeadsetInfo for them would restart the stream.
  if (fs.predictedDisplayPeriod > 0) {
    const float hz = std::round(1e9f / float(fs.predictedDisplayPeriod));
    if (hz >= 60 && hz <= 240) refresh_hz_ = hz;
  }
  step_ = "stream setup";
  ApplyPendingConfig();
  step_ = "eye views";
  SendInfoIfChanged(fs.predictedDisplayTime);
  step_ = "tracking";
  SendTracking(fs);
  step_ = "haptics";
  ApplyHaptics();
  step_ = "video";
  const bool show = fs.shouldRender && UpdateVideo(fs);

  XrCompositionLayerProjectionView pv[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                            {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
  XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
  const XrCompositionLayerBaseHeader* layers[1] = {reinterpret_cast<XrCompositionLayerBaseHeader*>(&layer)};
  XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
  ei.displayTime = fs.predictedDisplayTime;
  ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
  if (show) {
    // The picture where it was rendered: each eye at the pose the PC rendered for, with the field of view it rendered
    // (StreamConfig.fov, wider than the display's by the PC's margin). The runtime reprojects it to the head's pose.
    for (int e = 0; e < 2; e++) {
      const XrVector3f off{eye_offset_[e][0], eye_offset_[e][1], eye_offset_[e][2]};
      const XrVector3f d = Rotate(shown_pose_.orientation, off);
      pv[e].pose.orientation = shown_pose_.orientation;
      pv[e].pose.position = {shown_pose_.position.x + d.x, shown_pose_.position.y + d.y, shown_pose_.position.z + d.z};
      const float* t = cfg_.fov[e];
      if (t[0] != 0 || t[1] != 0 || t[2] != 0 || t[3] != 0)
        pv[e].fov = {std::atan(t[0]), std::atan(t[1]), std::atan(t[2]), std::atan(t[3])};
      else
        pv[e].fov = eye_fov_[e];
      pv[e].subImage.swapchain = swapchains_[e].handle;
      pv[e].subImage.imageRect = {{0, 0}, {swapchains_[e].width, swapchains_[e].height}};
    }
    layer.space = base_space_;
    layer.viewCount = 2;
    layer.views = pv;
    ei.layerCount = 1;
    ei.layers = layers;
  }
  step_ = "xrEndFrame";
  XrOk(xrEndFrame(session_, &ei), "xrEndFrame");
  step_ = "stats";
  SendStats(fs);
  step_ = "between frames";
  frame_done_ns_ = SteadyNs();
}

// The eyes as the runtime places them relative to the head: offsets (the IPD) and fields of view, sent to the PC.
void Receiver::SendInfoIfChanged(XrTime t) {
  XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
  li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
  li.displayTime = t;
  li.space = view_space_;
  XrViewState vs{XR_TYPE_VIEW_STATE};
  XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
  uint32_t n = 0;
  if (XR_FAILED(xrLocateViews(session_, &li, &vs, 2, &n, views)) || n < 2) return;
  const XrViewStateFlags ok = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
  if ((vs.viewStateFlags & ok) != ok) return;
  nlp::HeadsetInfo info{};
  info.magic = nlp::kMagic;
  info.version = nlp::kVersion;
  info.recommended_width = rec_width_;
  info.recommended_height = rec_height_;
  info.refresh_hz = refresh_hz_;
  for (int e = 0; e < 2; e++) {
    // The protocol has no eye rotation: a canted display (its view turned outwards) is sent as the same frustum seen
    // from the head's orientation, its angles moved by the view's yaw and pitch.
    const XrVector3f fwd = Rotate(views[e].pose.orientation, {0, 0, -1});
    const float yaw = std::atan2(fwd.x, -fwd.z), pitch = std::atan2(fwd.y, std::sqrt(fwd.x * fwd.x + fwd.z * fwd.z));
    XrFovf f = views[e].fov;
    f.angleLeft += yaw; f.angleRight += yaw; f.angleUp += pitch; f.angleDown += pitch;
    eye_fov_[e] = f;
    info.fov[e][0] = f.angleLeft; info.fov[e][1] = f.angleRight; info.fov[e][2] = f.angleUp; info.fov[e][3] = f.angleDown;
    info.eye_offset[e][0] = eye_offset_[e][0] = views[e].pose.position.x;
    info.eye_offset[e][1] = eye_offset_[e][1] = views[e].pose.position.y;
    info.eye_offset[e][2] = eye_offset_[e][2] = views[e].pose.position.z;
  }
  info.codecs = nlr::AvailableCodecs();
  std::strncpy(info.name, name_.c_str(), sizeof info.name - 1);
  bool changed = !info_sent_ || info.refresh_hz != sent_info_.refresh_hz;
  for (int e = 0; e < 2 && !changed; e++)
    for (int k = 0; k < 4; k++)
      if (std::fabs(info.fov[e][k] - sent_info_.fov[e][k]) > 0.002f) changed = true;
  for (int e = 0; e < 2 && !changed; e++)
    for (int k = 0; k < 3; k++)
      if (std::fabs(info.eye_offset[e][k] - sent_info_.eye_offset[e][k]) > 0.0005f) changed = true;
  if (changed && net_.Send(nlp::kHeadsetInfo, &info, sizeof info)) {
    sent_info_ = info;
    info_sent_ = true;
    Logf("headset info: %.0f Hz, IPD %.1f mm, fov L %.3f %.3f %.3f %.3f rad", info.refresh_hz,
         std::fabs(info.eye_offset[1][0] - info.eye_offset[0][0]) * 1000, info.fov[0][0], info.fov[0][1],
         info.fov[0][2], info.fov[0][3]);
  }
}

void Receiver::SendTracking(const XrFrameState& fs) {
  if (!net_.connected()) return;
  const XrTime display = fs.predictedDisplayTime;
  const XrTime target = display + horizon_ns_;
  nlp::Tracking t{};
  t.time = target;
  const XrSpaceLocationFlags pose_ok = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
  XrSpaceVelocity hv{XR_TYPE_SPACE_VELOCITY};
  XrSpaceLocation head{XR_TYPE_SPACE_LOCATION, &hv};
  if (XR_SUCCEEDED(xrLocateSpace(view_space_, base_space_, target, &head)) && (head.locationFlags & pose_ok) == pose_ok) {
    t.head_flags |= 1;
    PutPose(t.head, head.pose);
    if (hv.velocityFlags & XR_SPACE_VELOCITY_LINEAR_VALID_BIT) {
      t.head_flags |= 2;
      std::memcpy(t.head_linear_velocity, &hv.linearVelocity, 12);
      std::memcpy(t.head_angular_velocity, &hv.angularVelocity, 12);
    }
  }
  if (action_set_ && state_ == XR_SESSION_STATE_FOCUSED) {
    XrActiveActionSet aas{action_set_, XR_NULL_PATH};
    XrActionsSyncInfo si{XR_TYPE_ACTIONS_SYNC_INFO};
    si.countActiveActionSets = 1;
    si.activeActionSets = &aas;
    xrSyncActions(session_, &si);
    for (int h = 0; h < 2; h++) {
      nlp::ControllerState& c = t.hand[h];
      XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
      gi.subactionPath = hand_path_[h];
      auto f = [&](XrAction a) {
        XrActionStateFloat s{XR_TYPE_ACTION_STATE_FLOAT};
        gi.action = a;
        xrGetActionStateFloat(session_, &gi, &s);
        return s.isActive ? s.currentState : 0.0f;
      };
      auto b = [&](XrAction a) {
        XrActionStateBoolean s{XR_TYPE_ACTION_STATE_BOOLEAN};
        gi.action = a;
        xrGetActionStateBoolean(session_, &gi, &s);
        return s.isActive && s.currentState;
      };
      XrActionStatePose ps{XR_TYPE_ACTION_STATE_POSE};
      gi.action = a_grip_;
      xrGetActionStatePose(session_, &gi, &ps);
      if (ps.isActive) c.flags |= 1;
      c.trigger = f(a_trigger_);
      c.grip = f(a_squeeze_);
      XrActionStateVector2f vs{XR_TYPE_ACTION_STATE_VECTOR2F};
      gi.action = a_stick_;
      xrGetActionStateVector2f(session_, &gi, &vs);
      if (vs.isActive) { c.stick_x = vs.currentState.x; c.stick_y = vs.currentState.y; }
      if (b(a_btn_a_)) c.buttons |= nlp::kBtnA;
      if (b(a_btn_b_)) c.buttons |= nlp::kBtnB;
      if (b(a_menu_)) c.buttons |= nlp::kBtnMenu;
      if (b(a_stick_click_)) c.buttons |= nlp::kBtnStickClick;
      if (b(a_stick_touch_)) c.buttons |= nlp::kBtnStickTouch;
      if (b(a_trigger_touch_) || c.trigger > 0.05f) c.buttons |= nlp::kBtnTriggerTouch;
      if (c.trigger > 0.75f) c.buttons |= nlp::kBtnTriggerClick;
      if (c.grip > 0.75f) c.buttons |= nlp::kBtnGripClick;
      XrSpaceVelocity v{XR_TYPE_SPACE_VELOCITY};
      XrSpaceLocation l{XR_TYPE_SPACE_LOCATION, &v};
      if (XR_SUCCEEDED(xrLocateSpace(grip_space_[h], base_space_, display, &l)) && (l.locationFlags & pose_ok) == pose_ok) {
        c.flags |= 2;
        PutPose(c.pose, l.pose);
        if (v.velocityFlags & XR_SPACE_VELOCITY_LINEAR_VALID_BIT) {
          c.flags |= 4;
          std::memcpy(c.linear_velocity, &v.linearVelocity, 12);
          std::memcpy(c.angular_velocity, &v.angularVelocity, 12);
        }
      }
      XrSpaceLocation la{XR_TYPE_SPACE_LOCATION};
      if (XR_SUCCEEDED(xrLocateSpace(aim_space_[h], base_space_, display, &la))) PutPose(c.aim, la.pose);
    }
  }
  if (net_.Send(nlp::kTracking, &t, sizeof t)) sent_[sent_pos_++ % 256] = {target, display};
}

void Receiver::ApplyHaptics() {
  std::vector<nlp::Haptics> list;
  {
    std::lock_guard<std::mutex> l(haptic_mu_);
    list.swap(haptics_);
  }
  if (!action_set_ || state_ != XR_SESSION_STATE_FOCUSED) return;
  for (const auto& h : list) {
    if (h.hand > 1) continue;
    XrHapticActionInfo hi{XR_TYPE_HAPTIC_ACTION_INFO};
    hi.action = a_haptic_;
    hi.subactionPath = hand_path_[h.hand];
    XrHapticVibration v{XR_TYPE_HAPTIC_VIBRATION};
    v.amplitude = std::min(1.0f, std::max(0.0f, h.amplitude));
    v.duration = h.duration_s > 0 ? XrDuration(double(h.duration_s) * 1e9) : XR_MIN_HAPTIC_DURATION;
    v.frequency = h.frequency > 0 ? h.frequency : XR_FREQUENCY_UNSPECIFIED;
    xrApplyHapticFeedback(session_, &hi, reinterpret_cast<XrHapticBaseHeader*>(&v));
  }
}

// Draws the newest picture both eyes have decoded into the swapchains (once per picture). True when a picture can be
// shown (this one or an earlier one, still in the swapchains).
bool Receiver::UpdateVideo(const XrFrameState& fs) {
  if (!video_ready_ || !swapchains_[0].handle) return false;
  const auto left = decoders_[0].Ready(), right = decoders_[1].Ready();
  const nlr::VideoDecoder::Picture* pick[2] = {nullptr, nullptr};
  for (const auto& l : left)
    for (const auto& r : right)
      if (l.frame == r.frame && (!pick[0] || int32_t(l.frame - pick[0]->frame) > 0)) { pick[0] = &l; pick[1] = &r; }
  if (!pick[0] || (have_picture_ && int32_t(pick[0]->frame - shown_frame_) <= 0)) return have_picture_;
  for (int e = 0; e < 2; e++) decoders_[e].Hold(pick[e]->slot);
  nlr::VideoParams prm{};
  const bool warped = warp_.on;
  const int full = int(cfg_.output_size ? cfg_.output_size : uint32_t(swapchains_[0].width));
  prm.warp[0] = warped ? warp_.h : 0;
  prm.warp[1] = warped ? warp_.k : 0;
  prm.warp[2] = warped ? warp_.q : 0;
  prm.warp[3] = warped ? 1.0f / warp_.r : 1;
  prm.fovea[0] = warp_.Align(pick[0]->fovea[0], full);
  prm.fovea[1] = warp_.Align(pick[0]->fovea[1], full);
  prm.fovea[2] = warp_.edge;
  prm.fovea[3] = srgb_target_ ? 1.0f : 0.0f;
  prm.range[0] = decoders_[0].ten_bit ? nlr::kP010Scale : 1.0f;
  context_->UpdateSubresource(params_.Get(), 0, nullptr, &prm, 0, 0);
  context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  context_->IASetInputLayout(nullptr);
  context_->VSSetShader(vs_.Get(), nullptr, 0);
  context_->PSSetShader(ps_.Get(), nullptr, 0);
  context_->PSSetConstantBuffers(0, 1, params_.GetAddressOf());
  context_->PSSetSamplers(0, 1, sampler_.GetAddressOf());
  context_->RSSetState(raster_.Get());
  context_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
  context_->OMSetDepthStencilState(nullptr, 0);
  for (int e = 0; e < 2; e++) {
    Swapchain& sc = swapchains_[e];
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    if (!XrOk(xrAcquireSwapchainImage(sc.handle, &ai, &idx), "xrAcquireSwapchainImage")) return false;
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = XR_INFINITE_DURATION;
    xrWaitSwapchainImage(sc.handle, &wi);
    if (e == 1 && warped) {   // each eye has its own centre zone with the foveated encoder
      prm.fovea[0] = warp_.Align(pick[1]->fovea[0], full);
      prm.fovea[1] = warp_.Align(pick[1]->fovea[1], full);
      context_->UpdateSubresource(params_.Get(), 0, nullptr, &prm, 0, 0);
    }
    ID3D11RenderTargetView* rtv = sc.rtv[idx].Get();
    context_->OMSetRenderTargets(1, &rtv, nullptr);
    D3D11_VIEWPORT vp{0, 0, float(sc.width), float(sc.height), 0, 1};
    context_->RSSetViewports(1, &vp);
    ID3D11ShaderResourceView* srv[2] = {decoders_[e].luma(pick[e]->slot), decoders_[e].chroma(pick[e]->slot)};
    context_->PSSetShaderResources(0, 2, srv);
    context_->Draw(3, 0);
    ID3D11ShaderResourceView* none[2] = {nullptr, nullptr};
    context_->PSSetShaderResources(0, 2, none);
    context_->OMSetRenderTargets(0, nullptr, nullptr);
    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(sc.handle, &ri);
  }
  have_picture_ = true;
  shown_frame_ = pick[0]->frame;
  shown_pose_ = GetPose(pick[0]->pose);
  frames_shown_++;
  const double slack = double(SteadyNs() - std::max(pick[0]->ready_ns, pick[1]->ready_ns)) / 1e6;
  slacks_.push_back(float(slack));
  slack_sum_ += slack;
  slack_min_ = std::min(slack_min_, slack);
  // Latency: from the frame whose tracking this picture was rendered with to its display; the next poses are predicted
  // that much ahead (at most 100 ms).
  for (const auto& s : sent_)
    if (s.target == pick[0]->pose_time && s.target) {
      const int64_t lat = fs.predictedDisplayTime - s.display;
      if (lat > 0 && lat < 200000000) {
        latency_ns_ = latency_ns_ ? latency_ns_ + (lat - latency_ns_) / 20 : lat;
        horizon_ns_ = std::min<int64_t>(100000000, latency_ns_);
      }
      break;
    }
  return true;
}

void Receiver::SendStats(const XrFrameState&) {
  const int64_t now = SteadyNs();
  if (now - last_stats_ns_ < 1000000000) return;
  const double secs = last_stats_ns_ ? double(now - last_stats_ns_) / 1e9 : 1.0;
  last_stats_ns_ = now;
  const uint32_t dec = decoders_[0].decoded + decoders_[1].decoded;
  const uint64_t dns = decoders_[0].decode_ns_sum + decoders_[1].decode_ns_sum;
  const uint64_t bytes = net_.bytes_received;
  nlp::Stats s{};
  s.frames_received = frames_received_.exchange(0);
  s.frames_decoded = dec - last_decoded_;
  s.frames_shown = frames_shown_;
  const uint32_t dec_left = decoders_[0].decoded;
  const uint32_t left = dec_left - last_decoded_left_;
  last_decoded_left_ = dec_left;
  s.frames_replaced = left > frames_shown_ ? left - frames_shown_ : 0;
  const size_t ns = slacks_.size();
  s.slack_min_ms = ns ? float(slack_min_) : 0;
  s.slack_avg_ms = ns ? float(slack_sum_ / double(ns)) : 0;
  if (ns) {
    std::sort(slacks_.begin(), slacks_.end());
    s.slack_p05_ms = slacks_[ns * 5 / 100];
    s.slack_p95_ms = slacks_[ns * 95 / 100];
  }
  slacks_.clear();
  slack_sum_ = 0;
  slack_min_ = 1e9;
  s.decode_ms = s.frames_decoded ? float(double(dns - last_decode_ns_) / 1e6 / s.frames_decoded) : 0;
  s.network_kbps = float(double(bytes - last_bytes_) * 8 / 1000 / secs);
  last_decoded_ = dec;
  last_decode_ns_ = dns;
  last_bytes_ = bytes;
  stat_fps_ = float(frames_shown_ / secs);
  frames_shown_ = 0;
  stat_mbps_ = s.network_kbps / 1000;
  if (s.frames_decoded) stat_decode_ms_ = s.decode_ms;
  stat_slack_ = s.slack_p05_ms;
  stat_received_ = s.frames_received;
  stat_replaced_ = s.frames_replaced;
  if (net_.connected()) net_.Send(nlp::kStats, &s, sizeof s);
  nlc::Telemetry t{};
  t.version = 1;
  t.battery_pct = -1;
  t.charging = -1;
  t.battery_temp_dc = -1;
  t.thermal_status = -1;
  t.streaming = s.frames_received > 0 ? 1 : 0;
  t.display_hz = refresh_hz_;
  t.fps_shown = stat_fps_;
  t.decode_ms = stat_decode_ms_;
  t.network_mbps = stat_mbps_;
  t.slack_p05_ms = s.slack_p05_ms;
  t.frames_received = s.frames_received;
  t.frames_replaced = s.frames_replaced;
  control_.SendTelemetry(t);
}

void Receiver::SetCapabilities() {
  nlc::Capabilities c{};
  c.version = 1;
  c.app_version_code = 1;
  std::strncpy(c.app_version, "receiver 1", sizeof c.app_version - 1);
  std::strncpy(c.manufacturer, "PC", sizeof c.manufacturer - 1);
  std::strncpy(c.model, name_.c_str(), sizeof c.model - 1);
  std::strncpy(c.runtime, runtime_name_.c_str(), sizeof c.runtime - 1);
  c.runtime_major = uint16_t(XR_VERSION_MAJOR(runtime_version_));
  c.runtime_minor = uint16_t(XR_VERSION_MINOR(runtime_version_));
  c.runtime_patch = uint32_t(XR_VERSION_PATCH(runtime_version_));
  std::strncpy(c.system, system_name_.c_str(), sizeof c.system - 1);
  c.vendor_id = vendor_id_;
  c.recommended_width = rec_width_;
  c.recommended_height = rec_height_;
  c.codecs = nlr::AvailableCodecs();
  // What this receiver does with the stream: it expands compressed edges and plays the PC's sound. No colour modes,
  // sharpening or super resolution (the picture is shown as decoded), no microphone yet.
  c.features = nlc::kFeatEdgeWarp | nlc::kFeatAudioOut;
  control_.SetCapabilities(c);
}

// ---------------------------------------------------------------------------------------------------------------
// Console

void Receiver::ConsoleTick() {
  std::vector<std::string> lines;
  {
    std::lock_guard<std::mutex> l(console_mu_);
    lines.swap(console_lines_);
  }
  for (const auto& line : lines) ConsoleCommand(line);
  const int64_t now = SteadyNs();
  if (now - last_console_ns_ < 250000000) return;
  last_console_ns_ = now;
  const nlr::Control::Snapshot s = control_.Get();
  if (s.pairing && s.pairing_code != shown_code_) {
    shown_code_ = s.pairing_code;
    Log("");
    Log("    Pairing code: " + s.pairing_code + (s.pairing_wrong ? "   (the last code typed was wrong)" : ""));
    Log("    Type it in NewLink on " + s.connected_name + ".");
    Log("");
  } else if (!s.pairing) {
    shown_code_.clear();
  }
  if (s.connected && s.session != seen_session_) {
    seen_session_ = s.session;
    if (opt_.launch && !(s.flags & (nlc::kSteamVrRunning | nlc::kStreaming))) {
      if (control_.Launch(nlc::kSteamVr)) Log("asked " + s.connected_name + " to start SteamVR");
    } else if (s.flags & nlc::kSteamVrRunning) {
      Log(s.connected_name + " runs SteamVR: waiting for its NewLink driver");
    }
  }
  if (s.connected) return;
  // Not connected: the PCs heard, and the one to connect to.
  if (!s.wanting && !opt_.pc.empty()) {
    for (const auto& p : s.pcs)
      if (Lower(p.name).find(Lower(opt_.pc)) != std::string::npos) {
        Log("connecting to " + p.name + " (" + p.address + ")");
        control_.Choose(p.id);
        return;
      }
  }
  std::string key;
  for (const auto& p : s.pcs) key += p.name + "|";
  if (key != listed_key_) {
    listed_key_ = key;
    listed_ = s.pcs;
    if (s.pcs.empty()) {
      Log("no NewLink PC heard yet: start NewLink on the sending PC (same network)");
    } else {
      Log("NewLink PCs on the network:");
      for (size_t i = 0; i < s.pcs.size(); i++)
        Logf("  %zu. %s (%s)%s", i + 1, s.pcs[i].name.c_str(), s.pcs[i].address.c_str(),
             s.wanting && s.pcs[i].id == s.wanted ? "  <- connecting" : "");
      if (!s.wanting) Log("type its number to connect");
    }
  }
  // The last PC, reconnected to by itself once heard.
  if (s.wanting && s.has_last && s.wanted_last && !told_waiting_) {
    bool heard = false;
    for (const auto& p : s.pcs) heard |= p.id == s.wanted;
    if (!heard) {
      told_waiting_ = true;
      Log("waiting for " + s.last_name + ", the PC used last (or type the number of another PC)");
    }
  }
}

void Receiver::ConsoleCommand(const std::string& raw) {
  std::string line = Lower(raw);
  while (!line.empty() && std::isspace(static_cast<unsigned char>(line.back()))) line.pop_back();
  while (!line.empty() && std::isspace(static_cast<unsigned char>(line.front()))) line.erase(line.begin());
  if (line.empty()) return;
  if (line == "quit" || line == "exit" || line == "q") {
    g_quit = true;
  } else if (line == "list" || line == "l") {
    listed_key_ = "\x01";   // printed again at the next tick
  } else if (line == "steamvr") {
    Log(control_.Launch(nlc::kSteamVr) ? "asked the PC to start SteamVR" : "not connected to a PC");
  } else if (std::isdigit(static_cast<unsigned char>(line[0]))) {
    const size_t i = size_t(std::atoi(line.c_str()));
    if (i >= 1 && i <= listed_.size()) {
      Log("connecting to " + listed_[i - 1].name);
      control_.Choose(listed_[i - 1].id);
      listed_key_ = "\x01";
    } else {
      Log("no PC with that number");
    }
  } else {
    Log("commands: a PC's number, list, steamvr, quit");
  }
}

}  // namespace

int main(int argc, char** argv) {
  SetConsoleOutputCP(CP_UTF8);
  Options o;
  for (int i = 1; i < argc; i++) {
    const std::string a = argv[i];
    auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string(); };
    if (a == "--pc") o.pc = next();
    else if (a == "--name") o.name = next();
    else if (a == "--audio") o.audio = next();
    else if (a == "--no-launch") o.launch = false;
    else {
      std::printf("newlink_receiver [--pc <name>] [--name <reported name>] [--audio <output device> | off] [--no-launch]\n");
      return a == "--help" || a == "-h" ? 0 : 2;
    }
  }
  if (o.audio.empty()) o.audio = "*";
  const std::string dir = DataDir();
  {
    std::wstring w(dir.size() + 1, L'\0');
    w.resize(size_t(MultiByteToWideChar(CP_UTF8, 0, dir.c_str(), -1, &w[0], int(w.size()))) - 1);
    for (size_t i = 3; i <= w.size(); i++)
      if (i == w.size() || w[i] == L'\\') CreateDirectoryW(w.substr(0, i).c_str(), nullptr);
    g_log_file = _wfopen((w + L"\\receiver.log").c_str(), L"w");
  }
  SetConsoleCtrlHandler(OnConsoleCtrl, TRUE);
  WSADATA wsa;
  WSAStartup(MAKEWORD(2, 2), &wsa);
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
  Log("NewLink receiver: shows a NewLink stream from another PC on this PC's VR headset");
  int rc = Receiver(o).Run();
  MFShutdown();
  CoUninitialize();
  WSACleanup();
  if (g_log_file) std::fclose(g_log_file);
  return rc;
}
