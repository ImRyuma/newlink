// receiver_test: checks newlink_receiver's parts that need no headset.
//   1. The stream over loopback: NewLinkLink (the driver's side) connects to the receiver's StreamNet, both prove the
//      pairing key (nl_auth.h), and messages go both ways; a PC with a wrong key is turned away.
//   2. Decoding: pictures encoded by NewLink's Media Foundation encoder are decoded by the receiver's VideoDecoder
//      (each codec this GPU both encodes and decodes), with their frame numbers and poses.
//   3. The video shader (video_shader.h): BT.709 colours, and the edge compression undone where EdgeWarp::Forward says.
//   receiver_test [--size N]
// SPDX-License-Identifier: GPL-3.0-or-later
#include "../receiver/sock.h"

#include <windows.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <mfapi.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "../receiver/decoder.h"
#include "../receiver/net.h"
#include "../receiver/pairing.h"
#include "../receiver/video_shader.h"
#include "../src/encoder_mf.h"
#include "../src/newlink_link.h"

using Microsoft::WRL::ComPtr;

namespace {

int failures = 0;
void Check(bool ok, const std::string& what) {
  std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what.c_str());
  if (!ok) failures++;
}

template <class F>
bool WaitFor(F f, int ms) {
  for (int i = 0; i < ms / 10; i++) {
    if (f()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return f();
}

std::string Hex(const uint8_t* p, size_t n) {
  static const char* d = "0123456789abcdef";
  std::string s;
  for (size_t i = 0; i < n; i++) { s += d[p[i] >> 4]; s += d[p[i] & 15]; }
  return s;
}

std::string TempDir(const char* name) {
  char t[MAX_PATH];
  GetTempPathA(MAX_PATH, t);
  std::string d = std::string(t) + "newlink_receiver_test\\" + name;
  CreateDirectoryA((std::string(t) + "newlink_receiver_test").c_str(), nullptr);
  CreateDirectoryA(d.c_str(), nullptr);
  return d;
}

// ---------------------------------------------------------------------------------------------------------------

void TestStream() {
  std::printf("-- stream over loopback\n");
  // The receiver's side: a fresh id and one paired PC.
  nlr::Pairing rx;
  const std::string rdir = TempDir("receiver");
  DeleteFileA((rdir + "\\receiver_id").c_str());
  DeleteFileA((rdir + "\\paired_pcs").c_str());
  rx.Init(rdir);
  nlr::Pairing::Id pc_id;
  nlr::Pairing::Key key;
  nlr::Pairing::Random(pc_id.data(), 16);
  nlr::Pairing::Random(key.data(), 32);
  rx.Store(pc_id, key, "Test PC");
  // The PC's side: %APPDATA%\NewLink\pairing.txt as the NewLink app writes it.
  const std::string appdata = TempDir("appdata");
  CreateDirectoryA((appdata + "\\NewLink").c_str(), nullptr);
  auto write_pairing = [&](const nlr::Pairing::Key& k) {
    std::ofstream f(appdata + "\\NewLink\\pairing.txt", std::ios::trunc);
    f << "pc " << Hex(pc_id.data(), 16) << "\n";
    f << "headset " << Hex(rx.id().data(), 16) << " " << Hex(k.data(), 32) << " 2026-12-07T00:00:00Z Receiver\n";
  };
  _putenv_s("APPDATA", appdata.c_str());
  write_pairing(key);

  std::atomic<int> rx_connected{0}, rx_config{0}, rx_video{0};
  std::atomic<uint32_t> rx_video_frame{0};
  nlr::StreamNet net;
  net.Start(&rx, "Receiver test", [&](uint8_t type, const uint8_t* d, size_t n) {
              if (type == nlp::kStreamConfig && n >= sizeof(nlp::StreamConfig)) rx_config++;
              if (type == nlp::kVideo && n >= sizeof(nlp::VideoHeader)) {
                nlp::VideoHeader h;
                std::memcpy(&h, d, sizeof h);
                rx_video_frame = h.frame;
                rx_video++;
              }
            },
            [&](bool on) { if (on) rx_connected++; }, [](const std::string& s) { std::printf("      rx: %s\n", s.c_str()); });

  std::atomic<int> pc_info{0}, pc_tracking{0};
  {
    newlink::NewLinkLink link("127.0.0.1", nlp::kTcpPort);
    link.on_log([](const std::string& s) { std::printf("      pc: %s\n", s.c_str()); });
    link.on_message([&](uint8_t type, const uint8_t*, size_t n) {
      if (type == nlp::kHeadsetInfo && n >= sizeof(nlp::HeadsetInfo)) pc_info++;
      if (type == nlp::kTracking && n >= sizeof(nlp::Tracking)) pc_tracking++;
    });
    link.Start();
    Check(WaitFor([&] { return link.connected() && net.connected(); }, 8000), "a paired PC connects and both sides prove the key");
    nlp::HeadsetInfo info{};
    info.magic = nlp::kMagic;
    info.version = nlp::kVersion;
    nlp::Tracking t{};
    net.Send(nlp::kHeadsetInfo, &info, sizeof info);
    net.Send(nlp::kTracking, &t, sizeof t);
    nlp::StreamConfig c{};
    c.width = c.height = 1024;
    link.Send(nlp::kStreamConfig, &c, sizeof c);
    nlp::VideoHeader vh{};
    vh.frame = 42;
    const uint8_t au[1000] = {0, 0, 0, 1};
    link.SendVideo(vh, au, sizeof au);
    Check(WaitFor([&] { return pc_info == 1 && pc_tracking == 1; }, 3000), "the PC gets the receiver's headset info and tracking");
    Check(WaitFor([&] { return rx_config == 1 && rx_video == 1 && rx_video_frame == 42; }, 3000),
          "the receiver gets the stream configuration and a video frame");
    link.Stop();
  }
  Check(WaitFor([&] { return !net.connected(); }, 3000), "the receiver notices the PC leaving");

  // A PC with another key for this receiver: turned away.
  nlr::Pairing::Key wrong = key;
  wrong[0] ^= 1;
  write_pairing(wrong);
  {
    newlink::NewLinkLink link("127.0.0.1", nlp::kTcpPort);
    link.on_log([](const std::string& s) { std::printf("      pc: %s\n", s.c_str()); });
    link.Start();
    std::this_thread::sleep_for(std::chrono::milliseconds(2500));
    Check(!net.connected() && !link.connected() && rx_connected == 1, "a PC with a wrong key does not connect");
    link.Stop();
  }
  net.Stop();
}

// ---------------------------------------------------------------------------------------------------------------

struct Gpu {
  ComPtr<ID3D11Device> dev;
  ComPtr<ID3D11DeviceContext> ctx;
  ComPtr<IMFDXGIDeviceManager> mgr;
  UINT token = 0;
  ComPtr<ID3D11VertexShader> vs;
  ComPtr<ID3D11PixelShader> ps;
  ComPtr<ID3D11SamplerState> sampler;
  ComPtr<ID3D11Buffer> params;
};

bool InitGpu(Gpu& g) {
  D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
  if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                               D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT, &fl, 1,
                               D3D11_SDK_VERSION, &g.dev, nullptr, &g.ctx)))
    return false;
  ComPtr<ID3D11Multithread> mt;
  if (SUCCEEDED(g.ctx.As(&mt))) mt->SetMultithreadProtected(TRUE);
  if (FAILED(MFCreateDXGIDeviceManager(&g.token, &g.mgr)) || FAILED(g.mgr->ResetDevice(g.dev.Get(), g.token))) return false;
  ComPtr<ID3DBlob> vs, ps, err;
  if (FAILED(D3DCompile(nlr::kVideoShaders, std::strlen(nlr::kVideoShaders), "t", nullptr, nullptr, "VS", "vs_5_0", 0, 0, &vs, &err)) ||
      FAILED(D3DCompile(nlr::kVideoShaders, std::strlen(nlr::kVideoShaders), "t", nullptr, nullptr, "PS", "ps_5_0", 0, 0, &ps, &err))) {
    std::printf("shader: %s\n", err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
    return false;
  }
  g.dev->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &g.vs);
  g.dev->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &g.ps);
  D3D11_SAMPLER_DESC sd{};
  sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
  sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  sd.MaxLOD = D3D11_FLOAT32_MAX;
  g.dev->CreateSamplerState(&sd, &g.sampler);
  D3D11_BUFFER_DESC bd{};
  bd.ByteWidth = sizeof(nlr::VideoParams);
  bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  g.dev->CreateBuffer(&bd, nullptr, &g.params);
  return true;
}

// Draws a decoded picture into an RGBA texture of out x out pixels and reads it back.
std::vector<uint32_t> Render(Gpu& g, nlr::VideoDecoder& d, int slot, int out, const nlr::VideoParams& p) {
  D3D11_TEXTURE2D_DESC td{};
  td.Width = td.Height = UINT(out);
  td.MipLevels = td.ArraySize = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.BindFlags = D3D11_BIND_RENDER_TARGET;
  ComPtr<ID3D11Texture2D> rt, staging;
  g.dev->CreateTexture2D(&td, nullptr, &rt);
  td.BindFlags = 0;
  td.Usage = D3D11_USAGE_STAGING;
  td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  g.dev->CreateTexture2D(&td, nullptr, &staging);
  ComPtr<ID3D11RenderTargetView> rtv;
  g.dev->CreateRenderTargetView(rt.Get(), nullptr, &rtv);
  g.ctx->UpdateSubresource(g.params.Get(), 0, nullptr, &p, 0, 0);
  g.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  g.ctx->IASetInputLayout(nullptr);
  g.ctx->VSSetShader(g.vs.Get(), nullptr, 0);
  g.ctx->PSSetShader(g.ps.Get(), nullptr, 0);
  g.ctx->PSSetConstantBuffers(0, 1, g.params.GetAddressOf());
  g.ctx->PSSetSamplers(0, 1, g.sampler.GetAddressOf());
  ID3D11ShaderResourceView* srv[2] = {d.luma(slot), d.chroma(slot)};
  g.ctx->PSSetShaderResources(0, 2, srv);
  ID3D11RenderTargetView* r = rtv.Get();
  g.ctx->OMSetRenderTargets(1, &r, nullptr);
  D3D11_VIEWPORT vp{0, 0, float(out), float(out), 0, 1};
  g.ctx->RSSetViewports(1, &vp);
  g.ctx->Draw(3, 0);
  g.ctx->OMSetRenderTargets(0, nullptr, nullptr);
  g.ctx->CopyResource(staging.Get(), rt.Get());
  std::vector<uint32_t> px(size_t(out) * out);
  D3D11_MAPPED_SUBRESOURCE m;
  if (SUCCEEDED(g.ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
    for (int y = 0; y < out; y++) std::memcpy(&px[size_t(y) * out], static_cast<uint8_t*>(m.pData) + size_t(y) * m.RowPitch, size_t(out) * 4);
    g.ctx->Unmap(staging.Get(), 0);
  }
  return px;
}

int R(uint32_t p) { return int(p & 0xFF); }
int G(uint32_t p) { return int((p >> 8) & 0xFF); }
int B(uint32_t p) { return int((p >> 16) & 0xFF); }

// The test picture: top half a grey ramp across (value x * 255 / (size - 1)), bottom half one colour.
constexpr int kColor[3] = {200, 60, 40};
int Ramp(double x, int size) { return int(std::lround(std::min(std::max(x, 0.0), double(size - 1)) * 255.0 / (size - 1))); }

void TestCodec(Gpu& g, bool hevc, bool ten, int size) {
  const char* name = hevc ? (ten ? "HEVC Main10" : "HEVC") : "H.264";
  std::printf("-- %s, %d px\n", name, size);
  D3D11_TEXTURE2D_DESC td{};
  td.Width = td.Height = UINT(size);
  td.MipLevels = td.ArraySize = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  ComPtr<ID3D11Texture2D> src;
  g.dev->CreateTexture2D(&td, nullptr, &src);
  std::vector<uint32_t> px(size_t(size) * size);
  for (int y = 0; y < size; y++)
    for (int x = 0; x < size; x++) {
      const uint32_t v = uint32_t(Ramp(x, size));
      px[size_t(y) * size + x] = y < size / 2 ? (0xFF000000u | v << 16 | v << 8 | v)
                                              : (0xFF000000u | uint32_t(kColor[2]) << 16 | uint32_t(kColor[1]) << 8 | uint32_t(kColor[0]));
    }
  g.ctx->UpdateSubresource(src.Get(), 0, nullptr, px.data(), UINT(size * 4), 0);
  newlink::Nv12Converter conv;
  newlink::MfEncoder enc;
  newlink::EncoderConfig ec;
  ec.width = ec.height = size;
  ec.fps = 90;
  ec.bitrate_kbps = 40000;
  ec.hevc = hevc;
  ec.ten_bit = ten;
  std::string err;
  if (!conv.Init(g.dev.Get(), g.ctx.Get(), size, size, td.Format, size, size, &err, ten) || !enc.Init(g.dev.Get(), ec, &err)) {
    std::printf("      encoder: %s (skipped)\n", err.c_str());
    return;
  }
  nlr::VideoDecoder dec;
  std::atomic<int> key_asked{0};
  const bool started = dec.Start(g.dev.Get(), g.mgr.Get(), hevc ? nlp::kHevc : nlp::kH264, size, size,
                                 [](const std::string& s) { std::printf("      %s\n", s.c_str()); }, [&] { key_asked++; });
  Check(started, std::string(name) + ": the receiver's decoder starts");
  if (!started) return;
  const int kFrames = 30;
  std::vector<uint8_t> au;
  bool submitted = true;
  for (int f = 0; f < kFrames; f++) {
    ID3D11Texture2D* nv12 = conv.Convert(src.Get());
    if (!nv12 || !enc.Encode(nv12, int64_t(f) * 10'000'000 / 90, f == 0, au)) { std::printf("      encode failed\n"); return; }
    nlp::VideoHeader h{};
    h.flags = f == 0 ? 1 : 0;
    h.frame = 1000 + uint32_t(f);
    h.pose[3] = 1;
    h.pose[4] = float(f);   // position x: tells the frames apart
    h.pose_time = 5000 + f;
    submitted = dec.Submit(h, au.data(), au.size()) && submitted;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  Check(submitted, "every access unit is taken");
  Check(WaitFor([&] { return dec.decoded == uint32_t(kFrames); }, 5000),
        std::string("every frame decoded (") + std::to_string(dec.decoded.load()) + " of " + std::to_string(kFrames) + ")");
  Check(key_asked == 0, "no key frame asked for");
  const auto ready = dec.Ready();
  const nlr::VideoDecoder::Picture* last = ready.empty() ? nullptr : &ready.back();
  Check(last && last->frame == 1000 + kFrames - 1 && last->pose[4] == float(kFrames - 1) && last->pose_time == 5000 + kFrames - 1,
        "the newest picture keeps its frame number, pose and pose time");
  if (!last) return;
  std::printf("      decode time %.2f ms on average\n", double(dec.decode_ns_sum) / 1e6 / kFrames);
  Check(dec.ten_bit == ten, ten ? "10-bit pictures (P010)" : "8-bit pictures (NV12)");

  // Plain: the picture as encoded.
  nlr::VideoParams p{};
  p.warp[3] = 1;
  p.fovea[0] = p.fovea[1] = 0.5f;
  p.range[0] = dec.ten_bit ? nlr::kP010Scale : 1.0f;
  auto out = Render(g, dec, last->slot, size, p);
  int worst = 0;
  for (int x = 8; x < size - 8; x += size / 16) worst = std::max(worst, std::abs(G(out[size_t(size / 4) * size + x]) - Ramp(x, size)));
  Check(worst <= 6, "grey ramp within 6 levels (worst " + std::to_string(worst) + ")");
  const uint32_t c = out[size_t(size * 3 / 4) * size + size / 2];
  Check(std::abs(R(c) - kColor[0]) <= 8 && std::abs(G(c) - kColor[1]) <= 8 && std::abs(B(c) - kColor[2]) <= 8,
        "colour " + std::to_string(R(c)) + " " + std::to_string(G(c)) + " " + std::to_string(B(c)) + " (sent " +
            std::to_string(kColor[0]) + " " + std::to_string(kColor[1]) + " " + std::to_string(kColor[2]) + ")");

  // Edge compression: the picture was encoded at `size`, shown at `full`; output pixel u reads the encoded position
  // EdgeWarp::Forward(u, c).
  const int full = size * 3 / 2;
  const nlp::EdgeWarp w = nlp::EdgeWarp::Make(0.6f, 0.5f, float(size) / float(full));
  Check(w.on, "edge compression set up");
  p.warp[0] = w.h; p.warp[1] = w.k; p.warp[2] = w.q; p.warp[3] = 1.0f / w.r;
  p.fovea[2] = w.edge;
  out = Render(g, dec, last->slot, full, p);
  worst = 0;
  for (int x = 4; x < full - 4; x += full / 24) {
    const double u = (x + 0.5) / full, v = w.Forward(float(u), 0.5f);
    worst = std::max(worst, std::abs(G(out[size_t(full / 4) * full + x]) - Ramp(v * size - 0.5, size)));
  }
  Check(worst <= 6, "expanded edges where EdgeWarp::Forward puts them (worst " + std::to_string(worst) + " levels)");
  dec.Stop();
}

}  // namespace

int main(int argc, char** argv) {
  int size = 512;
  for (int i = 1; i < argc; i++)
    if (!std::strcmp(argv[i], "--size") && i + 1 < argc) size = std::atoi(argv[++i]) / 16 * 16;
  WSADATA wsa;
  WSAStartup(MAKEWORD(2, 2), &wsa);
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
  TestStream();
  Gpu g;
  if (!InitGpu(g)) {
    Check(false, "D3D11 device and shaders");
  } else {
    const uint32_t codecs = nlr::AvailableCodecs();
    for (bool hevc : {false, true}) {
      if (!(codecs & (1u << (hevc ? nlp::kHevc : nlp::kH264)))) { std::printf("-- %s: no decoder on this PC (skipped)\n", hevc ? "HEVC" : "H.264"); continue; }
      if (!newlink::MfEncoder::Available(g.dev.Get(), hevc)) { std::printf("-- %s: no encoder on this GPU (skipped)\n", hevc ? "HEVC" : "H.264"); continue; }
      TestCodec(g, hevc, false, size);
      if (hevc) TestCodec(g, true, true, size);   // the driver's default: HEVC Main10
    }
  }
  MFShutdown();
  std::printf(failures ? "%d failed\n" : "all passed\n", failures);
  return failures ? 1 : 0;
}
