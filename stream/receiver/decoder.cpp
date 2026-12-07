// SPDX-License-Identifier: GPL-3.0-or-later
#include "decoder.h"

#include <strmif.h>
#include <codecapi.h>
#include <mferror.h>
#include <mfidl.h>

#include <chrono>
#include <cstdio>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace nlr {
namespace {

int64_t SteadyNs() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::string Hr(const char* what, HRESULT hr) {
  char b[96];
  std::snprintf(b, sizeof b, "%s failed (0x%08lx)", what, static_cast<unsigned long>(hr));
  return b;
}

const GUID& Subtype(uint32_t codec) { return codec == nlp::kHevc ? MFVideoFormat_HEVC : MFVideoFormat_H264; }

// The synchronous decoder MFTs for a codec, the system's choice first (Microsoft's DXVA decoders: H.264 ships with
// Windows, HEVC comes with the "HEVC Video Extensions").
std::vector<ComPtr<IMFActivate>> FindDecoders(uint32_t codec) {
  std::vector<ComPtr<IMFActivate>> list;
  MFT_REGISTER_TYPE_INFO in{MFMediaType_Video, Subtype(codec)};
  IMFActivate** acts = nullptr;
  UINT32 n = 0;
  if (SUCCEEDED(MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER,
                          MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER, &in, nullptr,
                          &acts, &n))) {
    for (UINT32 i = 0; i < n; i++) {
      list.emplace_back(acts[i]);
      acts[i]->Release();
    }
    CoTaskMemFree(acts);
  }
  return list;
}

}  // namespace

uint32_t AvailableCodecs() {
  static const uint32_t codecs = [] {
    uint32_t c = 0;
    if (!FindDecoders(nlp::kH264).empty()) c |= 1u << nlp::kH264;
    if (!FindDecoders(nlp::kHevc).empty()) c |= 1u << nlp::kHevc;
    return c;
  }();
  return codecs;
}

bool VideoDecoder::Start(ID3D11Device* device, IMFDXGIDeviceManager* manager, uint32_t codec, int width, int height,
                         std::function<void(const std::string&)> log, std::function<void()> want_key_frame) {
  Stop();
  device_ = device;
  device_->GetImmediateContext(&context_);
  manager_ = manager;
  width_ = width;
  height_ = height;
  log_ = std::move(log);
  want_key_ = std::move(want_key_frame);
  if (!CreateMft(codec)) return false;
  {
    std::lock_guard<std::mutex> l(mu_);
    queue_.clear();
    ready_.clear();
    need_key_ = true;
  }
  in_flight_.clear();
  format_ = DXGI_FORMAT_UNKNOWN;
  held_ = -1;
  next_slot_ = 0;
  errors_ = 0;
  run_ = true;
  thread_ = std::thread(&VideoDecoder::Run, this);
  return true;
}

void VideoDecoder::Stop() {
  run_ = false;
  cv_.notify_all();
  if (thread_.joinable()) thread_.join();
  if (mft_) {
    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
    mft_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, 0);
  }
  mft_.Reset();
  for (int i = 0; i < kSlots; i++) { y_[i].Reset(); uv_[i].Reset(); tex_[i].Reset(); }
  retired_.clear();
  format_ = DXGI_FORMAT_UNKNOWN;
  context_.Reset();
  device_.Reset();
  manager_.Reset();
  std::lock_guard<std::mutex> l(mu_);
  queue_.clear();
  ready_.clear();
}

bool VideoDecoder::CreateMft(uint32_t codec) {
  const char* name = codec == nlp::kHevc ? "HEVC" : "H.264";
  for (auto& act : FindDecoders(codec)) {
    ComPtr<IMFTransform> t;
    if (FAILED(act->ActivateObject(IID_PPV_ARGS(&t)))) continue;
    ComPtr<IMFAttributes> attrs;
    UINT32 d3d11 = 0;
    if (FAILED(t->GetAttributes(&attrs)) || FAILED(attrs->GetUINT32(MF_SA_D3D11_AWARE, &d3d11)) || !d3d11) {
      act->ShutdownObject();
      continue;
    }
    attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
    ComPtr<ICodecAPI> api;
    if (SUCCEEDED(t.As(&api))) {
      VARIANT v;
      VariantInit(&v);
      v.vt = VT_BOOL;
      v.boolVal = VARIANT_TRUE;
      api->SetValue(&CODECAPI_AVLowLatencyMode, &v);
    }
    HRESULT hr = t->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(manager_.Get()));
    if (FAILED(hr)) { Log(Hr("decoder: D3D11 manager", hr)); act->ShutdownObject(); continue; }
    ComPtr<IMFMediaType> in;
    MFCreateMediaType(&in);
    in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    in->SetGUID(MF_MT_SUBTYPE, Subtype(codec));
    MFSetAttributeSize(in.Get(), MF_MT_FRAME_SIZE, UINT32(width_), UINT32(height_));
    in->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (FAILED(hr = t->SetInputType(0, in.Get(), 0))) { Log(Hr("decoder: input type", hr)); act->ShutdownObject(); continue; }
    mft_ = t;
    if (!SetOutput()) { mft_.Reset(); act->ShutdownObject(); continue; }
    MFT_OUTPUT_STREAM_INFO info{};
    mft_->GetOutputStreamInfo(0, &info);
    provides_samples_ = (info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
    if (!provides_samples_) { Log("decoder: the MFT does not give D3D11 pictures"); mft_.Reset(); act->ShutdownObject(); continue; }
    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    WCHAR fname[128] = L"";
    UINT32 len = 0;
    act->GetString(MFT_FRIENDLY_NAME_Attribute, fname, 128, &len);
    char n8[256] = "";
    WideCharToMultiByte(CP_UTF8, 0, fname, -1, n8, sizeof n8, nullptr, nullptr);
    Log(std::string("decoder: ") + name + " " + std::to_string(width_) + "x" + std::to_string(height_) + " with " + n8);
    return true;
  }
  Log(std::string("decoder: no hardware ") + name + " decoder" +
      (codec == nlp::kHevc ? " (install Microsoft's HEVC Video Extensions, or choose H.264 in NewLink on the sending PC)" : ""));
  return false;
}

// NV12 for 8-bit streams, P010 for HEVC Main10 (the driver's default with HEVC): the first of the two the decoder
// offers, which follows the stream's bit depth once it has seen it (MF_E_TRANSFORM_STREAM_CHANGE).
bool VideoDecoder::SetOutput() {
  for (DWORD i = 0;; i++) {
    ComPtr<IMFMediaType> t;
    HRESULT hr = mft_->GetOutputAvailableType(0, i, &t);
    if (FAILED(hr)) { Log(Hr("decoder: no NV12 or P010 output", hr)); return false; }
    GUID sub{};
    t->GetGUID(MF_MT_SUBTYPE, &sub);
    DXGI_FORMAT f = sub == MFVideoFormat_NV12 ? DXGI_FORMAT_NV12 : sub == MFVideoFormat_P010 ? DXGI_FORMAT_P010 : DXGI_FORMAT_UNKNOWN;
    if (f == DXGI_FORMAT_UNKNOWN) continue;
    if (FAILED(hr = mft_->SetOutputType(0, t.Get(), 0))) { Log(Hr("decoder: output type", hr)); return false; }
    return MakeTextures(f);
  }
}

// The ring of pictures the renderer reads, in the decoder's output format. Textures replaced while the renderer may
// still read them are kept until Stop.
bool VideoDecoder::MakeTextures(DXGI_FORMAT format) {
  if (format == format_) return true;
  {
    std::lock_guard<std::mutex> l(mu_);
    ready_.clear();
  }
  for (int i = 0; i < kSlots; i++) {
    if (tex_[i]) {
      retired_.push_back(tex_[i]);
      retired_.push_back(y_[i]);
      retired_.push_back(uv_[i]);
    }
    tex_[i].Reset(); y_[i].Reset(); uv_[i].Reset();
  }
  const bool ten = format == DXGI_FORMAT_P010;
  for (int i = 0; i < kSlots; i++) {
    D3D11_TEXTURE2D_DESC d{};
    d.Width = UINT(width_);
    d.Height = UINT(height_);
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = format;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    HRESULT hr = device_->CreateTexture2D(&d, nullptr, &tex_[i]);
    if (FAILED(hr)) { Log(Hr(ten ? "P010 texture" : "NV12 texture", hr)); return false; }
    D3D11_SHADER_RESOURCE_VIEW_DESC v{};
    v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    v.Texture2D.MipLevels = 1;
    v.Format = ten ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
    if (FAILED(hr = device_->CreateShaderResourceView(tex_[i].Get(), &v, &y_[i]))) { Log(Hr("luma view", hr)); return false; }
    v.Format = ten ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;
    if (FAILED(hr = device_->CreateShaderResourceView(tex_[i].Get(), &v, &uv_[i]))) { Log(Hr("chroma view", hr)); return false; }
  }
  format_ = format;
  ten_bit = ten;
  Log(std::string("decoder: ") + (ten ? "10-bit (P010)" : "8-bit (NV12)") + " pictures");
  return true;
}

bool VideoDecoder::Submit(const nlp::VideoHeader& h, const uint8_t* data, size_t size) {
  std::lock_guard<std::mutex> l(mu_);
  if (!run_) return false;
  if (need_key_) {
    if (!(h.flags & 1)) return true;   // waiting for the key frame already asked for
    need_key_ = false;
  }
  if (queue_.size() >= 8) {   // far behind: start again from a key frame
    queue_.clear();
    need_key_ = true;
    return false;
  }
  queue_.push_back({h, std::vector<uint8_t>(data, data + size), SteadyNs()});
  cv_.notify_one();
  return true;
}

std::vector<VideoDecoder::Picture> VideoDecoder::Ready() {
  std::lock_guard<std::mutex> l(mu_);
  return ready_;
}

void VideoDecoder::Run() {
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
  while (run_) {
    Unit u;
    {
      std::unique_lock<std::mutex> l(mu_);
      cv_.wait(l, [&] { return !run_ || !queue_.empty(); });
      if (!run_) break;
      u = std::move(queue_.front());
      queue_.pop_front();
    }
    if (!Feed(u) || !Drain()) {
      // Lost picture: the next ones refer to it. Flush and wait for a key frame.
      if (++errors_ <= 5) Log("decoder: frame " + std::to_string(u.h.frame) + " could not be decoded");
      mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
      in_flight_.clear();
      {
        std::lock_guard<std::mutex> l(mu_);
        need_key_ = true;
      }
      if (want_key_) want_key_();
    }
  }
  CoUninitialize();
}

bool VideoDecoder::Feed(Unit& u) {
  ComPtr<IMFMediaBuffer> buf;
  if (FAILED(MFCreateMemoryBuffer(DWORD(u.data.size()), &buf))) return false;
  BYTE* p = nullptr;
  if (FAILED(buf->Lock(&p, nullptr, nullptr))) return false;
  std::memcpy(p, u.data.data(), u.data.size());
  buf->Unlock();
  buf->SetCurrentLength(DWORD(u.data.size()));
  ComPtr<IMFSample> s;
  if (FAILED(MFCreateSample(&s))) return false;
  s->AddBuffer(buf.Get());
  s->SetSampleTime(LONGLONG(u.h.frame) * 100000);   // the frame number travels with the picture
  s->SetSampleDuration(100000);
  if (u.h.flags & 1) s->SetUINT32(MFSampleExtension_CleanPoint, TRUE);
  HRESULT hr = mft_->ProcessInput(0, s.Get(), 0);
  if (hr == MF_E_NOTACCEPTING) {   // pictures still inside: take them out first
    if (!Drain()) return false;
    hr = mft_->ProcessInput(0, s.Get(), 0);
  }
  if (FAILED(hr)) { Log(Hr("decoder: ProcessInput", hr)); return false; }
  in_flight_.push_back(std::move(u));
  in_flight_.back().data.clear();
  while (in_flight_.size() > 16) in_flight_.pop_front();
  return true;
}

bool VideoDecoder::Drain() {
  for (;;) {
    MFT_OUTPUT_DATA_BUFFER ob{};
    DWORD status = 0;
    HRESULT hr = mft_->ProcessOutput(0, 1, &ob, &status);
    if (ob.pEvents) ob.pEvents->Release();
    if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return true;
    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
      if (ob.pSample) ob.pSample->Release();
      if (!SetOutput()) return false;
      continue;
    }
    if (FAILED(hr)) { Log(Hr("decoder: ProcessOutput", hr)); return false; }
    ComPtr<IMFSample> sample;
    sample.Attach(ob.pSample);
    if (!sample) continue;
    LONGLONG t = 0;
    sample->GetSampleTime(&t);
    const uint32_t frame = uint32_t(t / 100000);
    Unit* u = nullptr;
    while (!in_flight_.empty() && in_flight_.front().h.frame != frame) in_flight_.pop_front();
    if (!in_flight_.empty()) u = &in_flight_.front();
    ComPtr<IMFMediaBuffer> mb;
    ComPtr<IMFDXGIBuffer> db;
    ComPtr<ID3D11Texture2D> tex;
    UINT sub = 0;
    if (FAILED(sample->GetBufferByIndex(0, &mb)) || FAILED(mb.As(&db)) || FAILED(db->GetResource(IID_PPV_ARGS(&tex))) ||
        FAILED(db->GetSubresourceIndex(&sub))) {
      Log("decoder: the picture is not a D3D11 texture");
      return false;
    }
    // A slot the renderer does not hold.
    int slot = next_slot_;
    for (int k = 0; k < kSlots && slot == held_; k++) slot = (slot + 1) % kSlots;
    next_slot_ = (slot + 1) % kSlots;
    D3D11_BOX box{0, 0, 0, UINT(width_) & ~1u, UINT(height_) & ~1u, 1};
    context_->CopySubresourceRegion(tex_[slot].Get(), 0, 0, 0, 0, tex.Get(), sub, &box);
    Picture pic;
    pic.slot = slot;
    pic.frame = frame;
    pic.ready_ns = SteadyNs();
    if (u) {
      std::memcpy(pic.pose, u->h.pose, sizeof pic.pose);
      pic.pose_time = u->h.pose_time;
      if (u->h.flags & nlp::kVideoFovea) {
        pic.fovea[0] = nlp::FoveaCoord(uint8_t(u->h.reserved & 0xFF));
        pic.fovea[1] = nlp::FoveaCoord(uint8_t(u->h.reserved >> 8));
      }
      decode_ns_sum += uint64_t(pic.ready_ns - u->arrived_ns);
      in_flight_.pop_front();
    }
    decoded++;
    std::lock_guard<std::mutex> l(mu_);
    for (size_t i = 0; i < ready_.size();)
      if (ready_[i].slot == slot) ready_.erase(ready_.begin() + long(i));
      else i++;
    ready_.push_back(pic);
  }
}

}  // namespace nlr
