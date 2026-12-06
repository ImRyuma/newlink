// newlink_desktop: the PC side of the NewLink headset app's desktop mode. Captures one PC screen (DXGI desktop
// duplication), encodes it with the GPU's HEVC encoder and sends it to the headset app over the NewLink protocol
// (nl_protocol.h, StreamConfig.mode = kModeDesktop), with the PC's sound. The headset shows it on a virtual screen and
// sends where its controller ray points (kPointer): this program moves the mouse there and clicks.
//
// Started by the NewLink PC app when the headset asks for the desktop (control channel, Launch kDesktop):
//   newlink_desktop.exe --host <headset IP> [--screen N] [--bitrate kbps] [--fps N] [--audio "" | off | <device>]
//                       [--parent <pid>]
// It ends when the headset leaves desktop mode or disconnects, or when the parent process ends.
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../src/audio.h"
#include "../src/encoder_mf.h"
#include "../src/newlink_link.h"
#include "../src/nl_protocol.h"

using Microsoft::WRL::ComPtr;

namespace {

void Log(const std::string& s) {
  std::printf("%s\n", s.c_str());
  std::fflush(stdout);
}

int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct Screen {
  ComPtr<IDXGIAdapter1> adapter;
  ComPtr<IDXGIOutput1> output;
  RECT rect;   // desktop coordinates, physical pixels
};

// The screens attached to the desktop, left to right, then top to bottom.
std::vector<Screen> ListScreens() {
  std::vector<Screen> list;
  ComPtr<IDXGIFactory1> f;
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) return list;
  ComPtr<IDXGIAdapter1> a;
  for (UINT i = 0; f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; i++, a.Reset()) {
    ComPtr<IDXGIOutput> o;
    for (UINT j = 0; a->EnumOutputs(j, &o) != DXGI_ERROR_NOT_FOUND; j++, o.Reset()) {
      DXGI_OUTPUT_DESC d;
      ComPtr<IDXGIOutput1> o1;
      if (FAILED(o->GetDesc(&d)) || !d.AttachedToDesktop || FAILED(o.As(&o1))) continue;
      list.push_back({a, o1, d.DesktopCoordinates});
    }
  }
  std::sort(list.begin(), list.end(), [](const Screen& x, const Screen& y) {
    return x.rect.left != y.rect.left ? x.rect.left < y.rect.left : x.rect.top < y.rect.top;
  });
  return list;
}

// Size the screen is encoded at: at most kMaxWidth wide, aspect kept, both a multiple of 16 (what decoders want).
constexpr int kMaxWidth = 2560;
void EncodeSize(int w, int h, int* ew, int* eh) {
  double s = w > kMaxWidth ? double(kMaxWidth) / w : 1.0;
  *ew = std::max(16, int(w * s) / 16 * 16);
  *eh = std::max(16, int(h * s + 8) / 16 * 16);
}

class Desktop {
 public:
  struct Options {
    std::string host, audio;
    std::string snapshot;   // test: write the first converted picture's brightness here (PGM) and stop
    int screen = 0, bitrate_kbps = 30000, fps = 60;
    DWORD parent = 0;
  };
  explicit Desktop(Options o) : o_(std::move(o)), link_(o_.host, 0) {}
  int Run();

 private:
  bool OpenScreen(int index);
  bool Capture(int timeout_ms);   // copies a new screen picture into last_; false when there is none
  void SendConfig();
  void OnMessage(uint8_t type, const uint8_t* data, size_t size);
  void Pointer(const nlp::Pointer& p);
  bool Snapshot(ID3D11Texture2D* nv12);

  Options o_;
  newlink::NewLinkLink link_;
  newlink::AudioCapture audio_;
  std::vector<Screen> screens_;
  int index_ = 0;
  ComPtr<ID3D11Device> device_;
  ComPtr<ID3D11DeviceContext> ctx_;
  ComPtr<IDXGIOutputDuplication> dup_;
  ComPtr<ID3D11Texture2D> last_;
  std::unique_ptr<newlink::Nv12Converter> conv_;
  std::unique_ptr<newlink::MfEncoder> enc_;
  RECT rect_{};   // the screen shown, desktop coordinates (cfg_mu_)
  int width_ = 0, height_ = 0, enc_w_ = 0, enc_h_ = 0;
  std::mutex cfg_mu_;
  nlp::StreamConfig cfg_{};
  nlp::DesktopInfo info_{};
  std::atomic<bool> connected_{false}, was_connected_{false}, quit_{false}, key_{true}, resend_{false};
  std::atomic<uint32_t> command_{0}, command_screen_{0};
  uint32_t buttons_ = 0, audio_seq_ = 0;
  std::atomic<int> volume_{100};   // PC sound sent to the headset, percent (NewLink's audio tab, ReadVolume)
  void ReadVolume();
};

// The headset volume set in NewLink's audio tab: the app keeps it in the file the SteamVR driver watches too
// (engine.js writeStreamLive, "headsetVolume=N" line), so that it changes while the desktop is shown.
void Desktop::ReadVolume() {
  char dir[MAX_PATH] = "";
  const DWORD n = GetEnvironmentVariableA("LOCALAPPDATA", dir, MAX_PATH);
  if (!n || n >= MAX_PATH) return;
  FILE* f = std::fopen((std::string(dir) + "\\NewLink\\stream-live.txt").c_str(), "rb");
  if (!f) return;
  char buf[1024];
  const std::string text = "\n" + std::string(buf, std::fread(buf, 1, sizeof buf - 1, f));
  std::fclose(f);
  const size_t at = text.find("\nheadsetVolume=");
  if (at == std::string::npos) return;
  const int v = std::clamp(std::atoi(text.c_str() + at + 15), 0, 100);
  if (v != volume_) { volume_ = v; Log("desktop: headset volume " + std::to_string(v) + "%"); }
}

bool Desktop::OpenScreen(int index) {
  screens_ = ListScreens();
  if (screens_.empty()) { Log("desktop: no screen found"); return false; }
  index_ = ((index % int(screens_.size())) + int(screens_.size())) % int(screens_.size());
  const Screen& s = screens_[size_t(index_)];
  dup_.Reset();
  last_.Reset();
  enc_.reset();
  conv_.reset();
  ctx_.Reset();
  device_.Reset();
  // The duplication needs a device on the screen's own GPU.
  D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
  UINT flags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT;
  if (FAILED(D3D11CreateDevice(s.adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, &fl, 1, D3D11_SDK_VERSION,
                               &device_, nullptr, &ctx_))) {
    Log("desktop: D3D11CreateDevice failed");
    return false;
  }
  ComPtr<ID3D10Multithread> mt;
  if (SUCCEEDED(ctx_.As(&mt))) mt->SetMultithreadProtected(TRUE);
  HRESULT hr = s.output->DuplicateOutput(device_.Get(), &dup_);
  if (FAILED(hr)) {
    char b[96];
    std::snprintf(b, sizeof b, "desktop: cannot capture screen %d (0x%08lx)", index_ + 1, hr);
    Log(b);
    return false;
  }
  DXGI_OUTDUPL_DESC dd;
  dup_->GetDesc(&dd);
  width_ = int(dd.ModeDesc.Width);   // the screen as the user sees it
  height_ = int(dd.ModeDesc.Height);
  EncodeSize(width_, height_, &enc_w_, &enc_h_);
  // A rotated monitor (portrait in Windows' display settings): the captured picture comes in the panel's own
  // orientation, turned back upright by the colour converter by the same angle, clockwise (checked in the headset).
  const bool sideways = dd.Rotation == DXGI_MODE_ROTATION_ROTATE90 || dd.Rotation == DXGI_MODE_ROTATION_ROTATE270;
  const int cap_w = sideways ? height_ : width_, cap_h = sideways ? width_ : height_;
  const D3D11_VIDEO_PROCESSOR_ROTATION turn =
      dd.Rotation == DXGI_MODE_ROTATION_ROTATE90 ? D3D11_VIDEO_PROCESSOR_ROTATION_90
      : dd.Rotation == DXGI_MODE_ROTATION_ROTATE180 ? D3D11_VIDEO_PROCESSOR_ROTATION_180
      : dd.Rotation == DXGI_MODE_ROTATION_ROTATE270 ? D3D11_VIDEO_PROCESSOR_ROTATION_270
                                                     : D3D11_VIDEO_PROCESSOR_ROTATION_IDENTITY;
  D3D11_TEXTURE2D_DESC td{};
  td.Width = UINT(cap_w);
  td.Height = UINT(cap_h);
  td.MipLevels = td.ArraySize = 1;
  td.Format = dd.ModeDesc.Format == DXGI_FORMAT_UNKNOWN ? DXGI_FORMAT_B8G8R8A8_UNORM : dd.ModeDesc.Format;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
  std::string err;
  if (FAILED(device_->CreateTexture2D(&td, nullptr, &last_)) ||
      !(conv_ = std::make_unique<newlink::Nv12Converter>())->Init(device_.Get(), ctx_.Get(), cap_w, cap_h, td.Format, enc_w_, enc_h_, &err)) {
    Log("desktop: converter: " + err);
    return false;
  }
  conv_->SetRotation(turn);
  if (turn != D3D11_VIDEO_PROCESSOR_ROTATION_IDENTITY) Log("desktop: rotated screen, captured at " + std::to_string(cap_w) + "x" + std::to_string(cap_h));
  newlink::EncoderConfig ec;
  ec.width = enc_w_;
  ec.height = enc_h_;
  ec.fps = o_.fps;
  ec.bitrate_kbps = o_.bitrate_kbps;
  ec.hevc = true;
  enc_ = std::make_unique<newlink::MfEncoder>();
  if (!enc_->Init(device_.Get(), ec, &err)) { Log("desktop: encoder: " + err); return false; }
  Log("desktop: screen " + std::to_string(index_ + 1) + " of " + std::to_string(screens_.size()) + ", " +
      std::to_string(width_) + "x" + std::to_string(height_) + ", encoded at " + std::to_string(enc_w_) + "x" +
      std::to_string(enc_h_) + " with " + enc_->name());
  {
    std::lock_guard<std::mutex> l(cfg_mu_);
    rect_ = s.rect;
    cfg_ = nlp::StreamConfig{};
    cfg_.codec = nlp::kHevc;
    cfg_.width = uint32_t(enc_w_);
    cfg_.height = uint32_t(enc_h_);
    cfg_.output_size = uint32_t(enc_w_);
    cfg_.fps = float(o_.fps);
    cfg_.bitrate_kbps = uint32_t(o_.bitrate_kbps);
    cfg_.audio = o_.audio == "off" ? 0 : nlp::kAudioToHeadset;
    cfg_.color_mode = nlp::kColorNatural;
    cfg_.sharpen = 1;   // 0 %: text is sharp already
    cfg_.mode = nlp::kModeDesktop;
    info_ = nlp::DesktopInfo{};
    info_.screen = uint32_t(index_);
    info_.screen_count = uint32_t(screens_.size());
    info_.width = uint32_t(width_);
    info_.height = uint32_t(height_);
    std::snprintf(info_.name, sizeof info_.name, "%d", index_ + 1);
  }
  key_ = true;
  return true;
}

bool Desktop::Capture(int timeout_ms) {
  if (!dup_) return false;
  DXGI_OUTDUPL_FRAME_INFO fi;
  ComPtr<IDXGIResource> res;
  HRESULT hr = dup_->AcquireNextFrame(UINT(std::max(0, timeout_ms)), &fi, &res);
  if (hr == DXGI_ERROR_WAIT_TIMEOUT) return false;
  if (FAILED(hr)) {
    // Access lost: mode change, a full-screen app, the lock screen or UAC's secure desktop. Open the screen again.
    Log("desktop: capture lost, reopening");
    dup_.Reset();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    if (OpenScreen(index_)) resend_ = true;
    return false;
  }
  bool updated = fi.LastPresentTime.QuadPart != 0 || fi.AccumulatedFrames > 0;
  ComPtr<ID3D11Texture2D> tex;
  if (updated && SUCCEEDED(res.As(&tex))) ctx_->CopyResource(last_.Get(), tex.Get());
  dup_->ReleaseFrame();
  return updated;
}

void Desktop::SendConfig() {
  nlp::StreamConfig c;
  nlp::DesktopInfo i;
  {
    std::lock_guard<std::mutex> l(cfg_mu_);
    c = cfg_;
    i = info_;
  }
  link_.Send(nlp::kStreamConfig, &c, sizeof c);
  link_.Send(nlp::kDesktopInfo, &i, sizeof i);
}

void Desktop::Pointer(const nlp::Pointer& p) {
  std::vector<INPUT> in;
  RECT r;
  {
    std::lock_guard<std::mutex> l(cfg_mu_);
    r = rect_;
  }
  if (p.u >= 0 && p.u <= 1 && p.v >= 0 && p.v <= 1 && r.right > r.left) {
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = std::max(2, GetSystemMetrics(SM_CXVIRTUALSCREEN)), vh = std::max(2, GetSystemMetrics(SM_CYVIRTUALSCREEN));
    const double x = r.left + p.u * (r.right - r.left - 1), y = r.top + p.v * (r.bottom - r.top - 1);
    INPUT m{};
    m.type = INPUT_MOUSE;
    m.mi.dx = LONG((x - vx) * 65535.0 / (vw - 1) + 0.5);
    m.mi.dy = LONG((y - vy) * 65535.0 / (vh - 1) + 0.5);
    m.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    in.push_back(m);
  }
  struct { uint32_t bit; DWORD down, up; } map[] = {
      {nlp::kPointerLeft, MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_LEFTUP},
      {nlp::kPointerRight, MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_RIGHTUP},
      {nlp::kPointerMiddle, MOUSEEVENTF_MIDDLEDOWN, MOUSEEVENTF_MIDDLEUP}};
  for (auto& b : map) {
    if ((p.buttons ^ buttons_) & b.bit) {
      INPUT m{};
      m.type = INPUT_MOUSE;
      m.mi.dwFlags = (p.buttons & b.bit) ? b.down : b.up;
      in.push_back(m);
    }
  }
  buttons_ = p.buttons;
  if (p.wheel) {
    INPUT m{};
    m.type = INPUT_MOUSE;
    m.mi.dwFlags = MOUSEEVENTF_WHEEL;
    m.mi.mouseData = DWORD(p.wheel);
    in.push_back(m);
  }
  if (p.hwheel) {
    INPUT m{};
    m.type = INPUT_MOUSE;
    m.mi.dwFlags = MOUSEEVENTF_HWHEEL;
    m.mi.mouseData = DWORD(p.hwheel);
    in.push_back(m);
  }
  if (!in.empty()) SendInput(UINT(in.size()), in.data(), sizeof(INPUT));
}

void Desktop::OnMessage(uint8_t type, const uint8_t* data, size_t size) {
  switch (type) {
    case nlp::kKeyFrameRequest: key_ = true; break;
    case nlp::kPointer:
      if (size >= sizeof(nlp::Pointer)) {
        nlp::Pointer p;
        std::memcpy(&p, data, sizeof p);
        Pointer(p);
      }
      break;
    case nlp::kDesktopCommand:
      if (size >= sizeof(uint32_t)) {   // headset apps before 0.1.9 send the command alone
        nlp::DesktopCommand c{};
        std::memcpy(&c, data, std::min(size, sizeof c));
        command_screen_ = c.screen;
        command_ = c.command;
      }
      break;
    default: break;
  }
}

// Test (--snapshot): the luma plane of a converted picture as a PGM image, to check what the headset gets.
bool Desktop::Snapshot(ID3D11Texture2D* nv12) {
  D3D11_TEXTURE2D_DESC d;
  nv12->GetDesc(&d);
  d.Usage = D3D11_USAGE_STAGING;
  d.BindFlags = 0;
  d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  d.MiscFlags = 0;
  ComPtr<ID3D11Texture2D> st;
  if (FAILED(device_->CreateTexture2D(&d, nullptr, &st))) return false;
  ctx_->CopyResource(st.Get(), nv12);
  D3D11_MAPPED_SUBRESOURCE m;
  if (FAILED(ctx_->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
  FILE* f = std::fopen(o_.snapshot.c_str(), "wb");
  if (f) {
    std::fprintf(f, "P5\n%u %u\n255\n", d.Width, d.Height);
    for (UINT y = 0; y < d.Height; y++) std::fwrite(static_cast<uint8_t*>(m.pData) + size_t(y) * m.RowPitch, 1, d.Width, f);
    std::fclose(f);
  }
  ctx_->Unmap(st.Get(), 0);
  return f != nullptr;
}

int Desktop::Run() {
  if (!OpenScreen(o_.screen)) return 1;
  if (!o_.snapshot.empty()) {
    for (int i = 0; i < 50 && !Capture(100); i++) {}
    ID3D11Texture2D* nv12 = conv_->Convert(last_.Get());
    bool ok = nv12 && Snapshot(nv12);
    Log(ok ? "desktop: snapshot written" : "desktop: snapshot failed");
    return ok ? 0 : 1;
  }
  link_.on_log([](const std::string& m) { Log("link: " + m); });
  link_.on_message([this](uint8_t t, const uint8_t* d, size_t n) { OnMessage(t, d, n); });
  link_.on_connection([this](bool up) {
    connected_ = up;
    if (up) { was_connected_ = true; resend_ = true; }
    else if (was_connected_) quit_ = true;   // the headset left: desktop mode is over
  });
  if (!link_.Start()) { Log("desktop: network unavailable"); return 1; }
  if (o_.audio != "off")
    audio_.Start(o_.audio, [this](const int16_t* pcm, size_t frames) {
      if (!connected_) return;
      std::vector<uint8_t> m(sizeof(nlp::AudioHeader) + frames * 4);
      nlp::AudioHeader h{audio_seq_++, 2, uint16_t(frames)};
      std::memcpy(m.data(), &h, sizeof h);
      newlink::ScaleVolume(pcm, reinterpret_cast<int16_t*>(m.data() + sizeof h), frames * 2, volume_);
      link_.Send(nlp::kAudio, m.data(), m.size());
    }, Log);
  HANDLE parent = o_.parent ? OpenProcess(SYNCHRONIZE, FALSE, o_.parent) : nullptr;
  const int64_t period = 1000 / std::max(10, o_.fps);
  const int64_t started = NowMs();
  int64_t last_sent = 0, last_volume = 0;
  uint32_t frame = 0;
  bool fresh = false;
  std::vector<uint8_t> out;
  while (!quit_) {
    if (parent && WaitForSingleObject(parent, 0) == WAIT_OBJECT_0) { Log("desktop: NewLink closed"); break; }
    if (!was_connected_ && NowMs() - started > 30000) { Log("desktop: the headset did not connect"); break; }
    if (NowMs() - last_volume >= 500) { last_volume = NowMs(); ReadVolume(); }
    const uint32_t cmd = command_.exchange(0);
    if (cmd == nlp::kDesktopQuit) { Log("desktop: closed from the headset"); break; }
    if (cmd == nlp::kDesktopNextScreen) {
      if (OpenScreen(index_ + 1)) resend_ = true;
    }
    if (cmd == nlp::kDesktopSelectScreen && int(command_screen_) != index_) {
      if (OpenScreen(int(command_screen_))) resend_ = true;
    }
    if (resend_.exchange(false) && connected_) { SendConfig(); key_ = true; }
    const int64_t now = NowMs();
    // Up to fps pictures per second while the screen changes; one every second while it does not, so that a
    // picture lost on the way does not stay wrong.
    fresh |= Capture(int(std::max<int64_t>(1, last_sent + period - now)));
    if (!connected_ || !last_ || !enc_) continue;
    const int64_t t = NowMs();
    if (t - last_sent < period) continue;
    const bool key = key_.exchange(false);
    if (!fresh && !key && t - last_sent < 1000) continue;
    fresh = false;
    ID3D11Texture2D* nv12 = conv_->Convert(last_.Get());
    if (!nv12 || !enc_->Encode(nv12, int64_t(frame) * 10000000 / o_.fps, key, out)) { key_ = true; continue; }
    nlp::VideoHeader vh{};
    vh.eye = 0;
    vh.flags = key ? 1 : 0;
    vh.frame = frame++;
    vh.pose[3] = 1;
    link_.SendVideo(vh, out.data(), out.size());
    last_sent = t;
  }
  audio_.Stop();
  link_.Stop();
  if (parent) CloseHandle(parent);
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);   // physical pixels everywhere
  Desktop::Options o;
  for (int i = 1; i + 1 < argc; i += 2) {
    std::string k = argv[i], v = argv[i + 1];
    if (k == "--host") o.host = v;
    else if (k == "--screen") o.screen = std::atoi(v.c_str());
    else if (k == "--bitrate") o.bitrate_kbps = std::clamp(std::atoi(v.c_str()), 2000, 200000);
    else if (k == "--fps") o.fps = std::clamp(std::atoi(v.c_str()), 10, 120);
    else if (k == "--audio") o.audio = v;
    else if (k == "--parent") o.parent = DWORD(std::strtoul(v.c_str(), nullptr, 10));
    else if (k == "--snapshot") o.snapshot = v;
  }
  if (o.host.empty() && o.snapshot.empty()) { Log("usage: newlink_desktop --host <headset IP> [--screen N] [--bitrate kbps] [--fps N]"); return 2; }
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  Desktop d(o);
  return d.Run();
}
