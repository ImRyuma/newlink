// enc_rate_test: checks that the hardware encoder follows a bitrate change while encoding (MfEncoder::SetBitrate, used
// by the adaptive bitrate). Pictures full of noise need more bits than any bitrate, so the frames come out at the
// bitrate asked: first 75 Mb/s, then 20 Mb/s, then 75 Mb/s again. No headset needed.
//   enc_rate_test [--size N] [--h264]
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "../src/encoder_mf.h"

using Microsoft::WRL::ComPtr;
using namespace newlink;

static int failures = 0;
static void Check(bool ok, const char* what) {
  std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) failures++;
}

int main(int argc, char** argv) {
  int size = 2208;
  bool hevc = true;
  for (int i = 1; i < argc; i++) {
    if (!std::strcmp(argv[i], "--size") && i + 1 < argc) size = std::atoi(argv[++i]);
    else if (!std::strcmp(argv[i], "--h264")) hevc = false;
  }
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  ComPtr<ID3D11Device> dev;
  ComPtr<ID3D11DeviceContext> ctx;
  D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
  if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT, &fl, 1,
                               D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
    std::printf("D3D11CreateDevice failed\n");
    return 1;
  }
  ComPtr<ID3D10Multithread> mt;
  if (SUCCEEDED(ctx.As(&mt))) mt->SetMultithreadProtected(TRUE);
  D3D11_TEXTURE2D_DESC td{};
  td.Width = td.Height = UINT(size);
  td.MipLevels = td.ArraySize = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  ComPtr<ID3D11Texture2D> tex;
  dev->CreateTexture2D(&td, nullptr, &tex);
  Nv12Converter conv;
  MfEncoder enc;
  EncoderConfig ec;
  ec.width = ec.height = size;
  ec.fps = 90;
  ec.bitrate_kbps = 75000;
  ec.hevc = hevc;
  std::string err;
  if (!conv.Init(dev.Get(), ctx.Get(), size, size, td.Format, size, size, &err) || !enc.Init(dev.Get(), ec, &err)) {
    std::printf("encoder: %s\n", err.c_str());
    return 1;
  }
  std::printf("encoder: %s, %d px\n", enc.name().c_str(), size);
  std::vector<uint32_t> px(size_t(size) * size);
  uint32_t seed = 1;
  std::vector<uint8_t> out;
  const int kbps[3] = {75000, 20000, 75000};
  double mbps[3] = {};
  bool set_ok = true;
  int frame = 0;
  for (int phase = 0; phase < 3; phase++) {
    if (phase) set_ok = enc.SetBitrate(kbps[phase]) && set_ok;
    size_t bytes = 0;
    int n = 0;
    for (int f = 0; f < 90; f++, frame++) {
      for (auto& p : px) { seed = seed * 1664525u + 1013904223u; p = seed | 0xFF000000u; }
      ctx->UpdateSubresource(tex.Get(), 0, nullptr, px.data(), UINT(size * 4), 0);
      ID3D11Texture2D* nv12 = conv.Convert(tex.Get());
      if (!nv12 || !enc.Encode(nv12, int64_t(frame) * 10'000'000 / 90, frame == 0, out)) { std::printf("encode failed\n"); return 1; }
      if (f >= 15) { bytes += out.size(); n++; }   // after the change has settled
    }
    mbps[phase] = bytes * 8.0 * 90 / n / 1e6;
    std::printf("      asked %d kb/s: %.1f Mb/s out\n", kbps[phase], mbps[phase]);
  }
  Check(set_ok, "the encoder takes a bitrate change while encoding");
  Check(std::fabs(mbps[1] - 20) < 6, "it encodes at the lower bitrate");
  Check(std::fabs(mbps[2] - mbps[0]) < mbps[0] * 0.2 && mbps[2] > 50, "and back at the higher one");
  std::printf(failures ? "%d failed\n" : "all passed\n", failures);
  return failures ? 1 : 0;
}
