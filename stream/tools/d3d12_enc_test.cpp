// d3d12_enc_test: encodes the same frames with each encoder (Media Foundation, NVENC, D3D12; the _zone variants with a
// sharp zone in the middle), as the driver does (RGBA -> Nv12Converter -> encoder), and writes the streams plus the
// raw frames given to the encoders, so that a decoder can check them:
//   ffmpeg -i nvenc.hevc -s WxH -pix_fmt nv12 -i ref.yuv -lavfi psnr -f null -
// Usage: d3d12_enc_test <picture.png> <out dir> [frames=180] [size=1792] [10bit=0] [kbps=75000] [encoders]
// encoders: comma-separated list among mf, nvenc, nvenc_zone, d3d12, d3d12_zone (default: all).
// The picture's left half (a side-by-side screenshot) pans left and right, like a head turning, once every PERIOD
// frames (environment, default 180). PAIR=1 encodes each frame twice at once with two encoders of the same kind, as
// the driver does for two eyes; the time is then the slower of the two.
#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <mfapi.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <sstream>
#include <thread>
#include <string>
#include <vector>

#include "../src/encoder_d3d12.h"
#include "../src/encoder_mf.h"
#include "../src/encoder_nvenc.h"

using Microsoft::WRL::ComPtr;
using namespace newlink;

static bool LoadRgba(const wchar_t* path, UINT* w, UINT* h, std::vector<uint8_t>* px) {
  ComPtr<IWICImagingFactory> wic;
  ComPtr<IWICBitmapDecoder> dec;
  ComPtr<IWICBitmapFrameDecode> fr;
  ComPtr<IWICFormatConverter> cv;
  if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) ||
      FAILED(wic->CreateDecoderFromFilename(path, nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &dec)) ||
      FAILED(dec->GetFrame(0, &fr)) || FAILED(wic->CreateFormatConverter(&cv)) ||
      FAILED(cv->Initialize(fr.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) ||
      FAILED(cv->GetSize(w, h)))
    return false;
  px->resize(size_t(*w) * *h * 4);
  return SUCCEEDED(cv->CopyPixels(nullptr, *w * 4, UINT(px->size()), px->data()));
}

int main(int argc, char** argv) {
  if (argc < 3) {
    std::printf("usage: d3d12_enc_test <picture.png> <out dir> [frames=180] [size=1792] [10bit=0] [kbps=75000] [encoders]\n");
    return 1;
  }
  const int frames = argc > 3 ? std::atoi(argv[3]) : 180;
  const int size = argc > 4 ? std::atoi(argv[4]) : 1792;
  const bool ten = argc > 5 && std::atoi(argv[5]) != 0;
  const int kbps = argc > 6 ? std::atoi(argv[6]) : 75000;
  const std::string only = argc > 7 ? argv[7] : "";
  const std::string out_dir = argv[2];
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  MFStartup(MF_VERSION);

  UINT pw, ph;
  std::vector<uint8_t> pic;
  std::wstring wpath(argv[1], argv[1] + std::strlen(argv[1]));
  if (!LoadRgba(wpath.c_str(), &pw, &ph, &pic)) { std::printf("cannot read %s\n", argv[1]); return 1; }
  const UINT eye_w = pw >= 2 * ph ? pw / 2 : pw;
  if (eye_w < UINT(size) + 64 || ph < UINT(size)) { std::printf("picture too small\n"); return 1; }

  ComPtr<IDXGIFactory6> fac;
  ComPtr<IDXGIAdapter1> ad;
  CreateDXGIFactory2(0, IID_PPV_ARGS(&fac));
  fac->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&ad));
  ComPtr<ID3D11Device> dev;
  ComPtr<ID3D11DeviceContext> ctx;
  if (FAILED(D3D11CreateDevice(ad.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0,
                               D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
    std::printf("no D3D11 device\n");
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
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
  ComPtr<ID3D11Texture2D> rgba;
  dev->CreateTexture2D(&td, nullptr, &rgba);
  Nv12Converter conv;
  std::string err;
  if (!conv.Init(dev.Get(), ctx.Get(), size, size, td.Format, size, size, &err, ten)) { std::printf("converter: %s\n", err.c_str()); return 1; }
  D3D11_TEXTURE2D_DESC sd{};
  conv.output()->GetDesc(&sd);
  sd.Usage = D3D11_USAGE_STAGING;
  sd.BindFlags = 0;
  sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  ComPtr<ID3D11Texture2D> staging;
  dev->CreateTexture2D(&sd, nullptr, &staging);

  EncoderConfig ec;
  ec.width = ec.height = size;
  ec.fps = 90;
  ec.bitrate_kbps = kbps;
  ec.hevc = true;
  ec.min_qp = 10;
  ec.ten_bit = ten;
  // ZONE_QP / EDGE_QP: the QP map's offsets for the _zone encoders; MIN_QP: the quantizer floor (default 10).
  if (getenv("ZONE_QP")) ec.zone_qp = std::atoi(getenv("ZONE_QP"));
  if (getenv("EDGE_QP")) ec.edge_qp = std::atoi(getenv("EDGE_QP"));
  if (getenv("MIN_QP")) ec.min_qp = std::atoi(getenv("MIN_QP"));
  const bool pair = getenv("PAIR") && std::atoi(getenv("PAIR")) != 0;
  const int period = getenv("PERIOD") ? std::max(2, std::atoi(getenv("PERIOD"))) : 180;
  struct Enc { std::string name; std::unique_ptr<VideoEncoder> e[2]; bool zone; FILE* f; double ms = 0, ms_max = 0; size_t bytes = 0; int n = 0, slow = 0; };
  std::vector<Enc> encs;
  std::stringstream list(only.empty() ? "mf,nvenc,nvenc_zone,d3d12,d3d12_zone" : only);
  for (std::string kind; std::getline(list, kind, ',');) {
    Enc e;
    e.name = kind;
    e.zone = kind.size() > 5 && kind.compare(kind.size() - 5, 5, "_zone") == 0;
    for (int i = 0; i < (pair ? 2 : 1); i++) {
      bool ok = false;
      if (kind == "mf") { auto m = std::make_unique<MfEncoder>(); ok = m->Init(dev.Get(), ec, &err); e.e[i] = std::move(m); }
      else if (kind.rfind("nvenc", 0) == 0) { auto m = std::make_unique<NvencEncoder>(); ok = m->Init(dev.Get(), ec, &err); e.e[i] = std::move(m); }
      else if (kind.rfind("d3d12", 0) == 0) { auto m = std::make_unique<D3d12Encoder>(); ok = m->Init(dev.Get(), ec, &err); e.e[i] = std::move(m); }
      else { std::printf("unknown encoder %s\n", kind.c_str()); return 1; }
      if (!ok) { std::printf("%s: %s\n", kind.c_str(), err.c_str()); return 1; }
    }
    std::printf("%-11s %s\n", kind.c_str(), e.e[0]->name().c_str());
    encs.push_back(std::move(e));
  }
  for (auto& e : encs) e.f = std::fopen((out_dir + "\\" + e.name + ".hevc").c_str(), "wb");
  FILE* ref = std::fopen((out_dir + "\\ref.yuv").c_str(), "wb");

  const UINT range = eye_w - UINT(size), y0 = (ph - UINT(size)) / 2;
  std::vector<uint8_t> out;
  for (int f = 0; f < frames; f++) {
    const UINT x0 = UINT(std::lround(range / 2.0 + (range / 2.0 - 1) * std::sin(2 * 3.14159265 * f / double(period))));
    D3D11_BOX box{0, 0, 0, UINT(size), UINT(size), 1};
    ctx->UpdateSubresource(rgba.Get(), 0, &box, &pic[(size_t(y0) * pw + x0) * 4], pw * 4, 0);
    ID3D11Texture2D* nv12 = conv.Convert(rgba.Get());
    static const bool no_ref = getenv("NO_REF") != nullptr;
    if (!no_ref) ctx->CopyResource(staging.Get(), nv12);
    D3D11_MAPPED_SUBRESOURCE m;
    if (!no_ref && SUCCEEDED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
      const UINT bpp = ten ? 2 : 1;
      const uint8_t* p = static_cast<const uint8_t*>(m.pData);
      for (int j = 0; j < size; j++) std::fwrite(p + size_t(j) * m.RowPitch, 1, size_t(size) * bpp, ref);
      for (int j = 0; j < size / 2; j++) std::fwrite(p + size_t(size + j) * m.RowPitch, 1, size_t(size) * bpp, ref);
      ctx->Unmap(staging.Get(), 0);
    }
    for (auto& e : encs) {
      std::vector<uint8_t> out2;
      bool ok2 = true;
      for (auto& x : e.e)
        if (x && e.zone) x->SetZone(0.3f, 0.3f, 0.7f, 0.7f);
      auto t0 = std::chrono::steady_clock::now();
      std::thread twin;
      if (e.e[1]) twin = std::thread([&] { ok2 = e.e[1]->Encode(nv12, int64_t(f) * 10'000'000 / 90, f == 0, out2); });
      const bool ok = e.e[0]->Encode(nv12, int64_t(f) * 10'000'000 / 90, f == 0, out);
      if (twin.joinable()) twin.join();
      if (!ok || !ok2) { std::printf("%s: encode failed at frame %d\n", e.name.c_str(), f); return 1; }
      const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
      if (f >= 10) {
        e.ms += ms; e.ms_max = ms > e.ms_max ? ms : e.ms_max; e.bytes += out.size(); e.n++;
        if (ms > 1000.0 / 90) e.slow++;
      }
      std::fwrite(out.data(), 1, out.size(), e.f);
    }
  }
  std::fclose(ref);
  for (auto& e : encs) {
    std::fclose(e.f);
    std::printf("%-11s %6.2f ms (max %6.2f, %d over 11.1 ms), %6.1f kB/frame, %6.1f Mb/s\n", e.name.c_str(), e.ms / e.n,
                e.ms_max, e.slow, e.bytes / 1024.0 / e.n,
                e.bytes * 8.0 / 1e6 / (e.n / 90.0));
  }
  return 0;
}
