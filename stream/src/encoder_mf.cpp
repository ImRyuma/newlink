#include "encoder_mf.h"

#include <d3d11_1.h>
#include <strmif.h>
#include <codecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>

#include <cstdio>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace newlink {
namespace {

std::string Narrow(const wchar_t* w) {
  std::string s;
  for (; w && *w; ++w) s += (*w < 128) ? char(*w) : '?';
  return s;
}

std::string Hr(const char* what, HRESULT hr) {
  char b[96];
  std::snprintf(b, sizeof b, "%s failed (0x%08lX)", what, static_cast<unsigned long>(hr));
  return b;
}

// Rate control buffer of two frames at the mean bitrate. With the encoder's default (about a second) a frame of fast
// head motion grew to 4 or 5 times the mean: it took that much longer to send and to decode, and the headset showed a
// late picture, which looked like a jump. Low latency streaming keeps every frame close to the mean instead.
ULONG VbvBits(int kbps, float fps) { return ULONG(double(kbps) * 1000.0 * 2.0 / double(fps > 1 ? fps : 90)); }

HRESULT SetUi4(ICodecAPI* c, const GUID& g, ULONG v) {
  VARIANT var;
  VariantInit(&var);
  var.vt = VT_UI4;
  var.ulVal = v;
  return c->SetValue(&g, &var);
}

HRESULT SetBool(ICodecAPI* c, const GUID& g, bool v) {
  VARIANT var;
  VariantInit(&var);
  var.vt = VT_BOOL;
  var.boolVal = v ? VARIANT_TRUE : VARIANT_FALSE;
  return c->SetValue(&g, &var);
}

// NAL unit types present in an Annex-B buffer (HEVC: (b >> 1) & 0x3F, H.264: b & 0x1F).
bool HasNal(const std::vector<uint8_t>& d, bool hevc, int type) {
  for (size_t i = 0; i + 4 < d.size(); i++) {
    if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
      int t = hevc ? (d[i + 3] >> 1) & 0x3F : d[i + 3] & 0x1F;
      if (t == type) return true;
      i += 2;
    }
  }
  return false;
}

// Removes the NAL units the headset has no use for from an Annex-B access unit: access unit delimiters (HEVC type 35,
// H.264 type 9; the headset app takes the first NAL to tell key frames apart) and filler data (HEVC 38, H.264 12),
// which constant-bitrate encoders add to still pictures to keep their rate: it only costs Wi-Fi airtime and decoder
// time. Returns the filler bytes removed. Encoders put the delimiter first: when nothing else goes, it is cut off in
// place instead of copying the frame.
size_t StripNals(std::vector<uint8_t>& d, bool hevc) {
  auto type = [&](size_t h) { return h < d.size() ? (hevc ? (d[h] >> 1) & 0x3F : d[h] & 0x1F) : -1; };
  auto filler = [&](size_t h) { return type(h) == (hevc ? 38 : 12); };
  auto drop = [&](size_t h) { return type(h) == (hevc ? 35 : 9) || filler(h); };
  std::vector<size_t> starts;  // offsets of start codes (00 00 01, or 00 00 00 01 counted from its first zero)
  size_t dropped = 0, filler_bytes = 0;
  for (size_t i = 0; i + 3 < d.size(); i++) {
    if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
      starts.push_back(i > 0 && d[i - 1] == 0 ? i - 1 : i);
      if (drop(i + 3)) dropped++;
      i += 2;
    }
  }
  if (!dropped) return 0;
  const size_t head0 = starts[0] + (d[starts[0] + 2] == 1 ? 3 : 4);
  if (dropped == 1 && drop(head0) && !filler(head0)) {
    d.erase(d.begin(), d.begin() + long(starts.size() > 1 ? starts[1] : d.size()));
    return 0;
  }
  std::vector<uint8_t> out;
  out.reserve(d.size());
  for (size_t k = 0; k < starts.size(); k++) {
    size_t s = starts[k], e = k + 1 < starts.size() ? starts[k + 1] : d.size();
    const size_t h = s + (d[s + 2] == 1 ? 3 : 4);
    if (drop(h)) { if (filler(h)) filler_bytes += e - s; continue; }
    out.insert(out.end(), d.begin() + long(s), d.begin() + long(e));
  }
  d.swap(out);
  return filler_bytes;
}

}  // namespace

MfEncoder::~MfEncoder() { Release(); }

void MfEncoder::Release() {
  if (mft_) {
    if (streaming_) {
      mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
      mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
    }
    mft_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, 0);
  }
  mft_.Reset();
  events_.Reset();
  codec_.Reset();
  manager_.Reset();
  streaming_ = false;
  async_ = false;
  need_input_ = 0;
  header_.clear();
}

namespace {

// The adapter a D3D11 device runs on.
bool DeviceAdapter(ID3D11Device* device, DXGI_ADAPTER_DESC* ad) {
  ComPtr<IDXGIDevice> dxgi;
  ComPtr<IDXGIAdapter> adapter;
  return device && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) && SUCCEEDED(dxgi->GetAdapter(&adapter)) &&
         SUCCEEDED(adapter->GetDesc(ad));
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

void Take(IMFActivate** acts, UINT32 count, std::vector<ComPtr<IMFActivate>>* out) {
  for (UINT32 i = 0; i < count; i++) {
    out->push_back(acts[i]);
    acts[i]->Release();
  }
  CoTaskMemFree(acts);
}

}  // namespace

// The hardware encoders of the device's own GPU, best first. MFTEnumEx does not say which GPU an encoder belongs to
// (MFT_ENUM_ADAPTER_LUID stays empty), so on a PC with two GPUs (a gaming laptop, or a desktop whose integrated
// graphics are on) the first one listed could be another GPU's, which then fails (SET_D3D_MANAGER) and leaves the
// stream without a picture. MFTEnum2 lists only the given adapter's; if it finds none, the encoders whose vendor
// matches the GPU's are kept. Another vendor's encoder is never tried.
std::vector<ComPtr<IMFActivate>> MfEncoder::Candidates(ID3D11Device* device, bool hevc, std::string* how) {
  std::vector<ComPtr<IMFActivate>> out;
  MFT_REGISTER_TYPE_INFO in{MFMediaType_Video, MFVideoFormat_NV12};
  MFT_REGISTER_TYPE_INFO ot{MFMediaType_Video, hevc ? MFVideoFormat_HEVC : MFVideoFormat_H264};
  const UINT32 flags = MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER;
  DXGI_ADAPTER_DESC ad{};
  if (!DeviceAdapter(device, &ad)) return out;
  IMFActivate** acts = nullptr;
  UINT32 count = 0;
  ComPtr<IMFAttributes> filter;
  if (SUCCEEDED(MFCreateAttributes(&filter, 1)) &&
      SUCCEEDED(filter->SetBlob(MFT_ENUM_ADAPTER_LUID, reinterpret_cast<const UINT8*>(&ad.AdapterLuid), sizeof ad.AdapterLuid)) &&
      SUCCEEDED(MFTEnum2(MFT_CATEGORY_VIDEO_ENCODER, flags, &in, &ot, filter.Get(), &acts, &count)) && count) {
    Take(acts, count, &out);
    if (how) *how = "for this GPU";
    return out;
  }
  if (acts) CoTaskMemFree(acts);
  acts = nullptr;
  count = 0;
  if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, flags, &in, &ot, &acts, &count))) return out;
  char vendor[16];
  std::snprintf(vendor, sizeof vendor, "VEN_%04X", ad.VendorId);
  for (UINT32 i = 0; i < count; i++) {
    wchar_t* w = nullptr;
    UINT32 n = 0;
    bool same = false;
    if (SUCCEEDED(acts[i]->GetAllocatedString(MFT_ENUM_HARDWARE_VENDOR_ID_Attribute, &w, &n))) {
      same = _stricmp(Narrow(w).c_str(), vendor) == 0;
      CoTaskMemFree(w);
    }
    if (same) out.push_back(acts[i]);
    acts[i]->Release();
  }
  CoTaskMemFree(acts);
  if (how) *how = "of this GPU's vendor";
  return out;
}

bool MfEncoder::Available(ID3D11Device* device, bool hevc) { return !Candidates(device, hevc, nullptr).empty(); }

bool MfEncoder::Init(ID3D11Device* device, const EncoderConfig& c, std::string* error) {
  Release();
  c_ = c;
  HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
  if (FAILED(hr)) { *error = Hr("MFStartup", hr); return false; }
  const char* codec = c.hevc ? "HEVC" : "H.264";
  DXGI_ADAPTER_DESC ad{};
  const std::string gpu = DeviceAdapter(device, &ad) ? Narrow(ad.Description) : "this GPU";
  std::string how;
  const std::vector<ComPtr<IMFActivate>> cands = Candidates(device, c.hevc, &how);
  if (cands.empty()) { *error = std::string("no hardware ") + codec + " encoder on " + gpu; return false; }
  // One after the other until one takes the device and the format: drivers sometimes list an encoder that then
  // refuses (a size it does not do, a GPU switched off on a laptop).
  std::string tried;
  for (const ComPtr<IMFActivate>& a : cands) {
    std::string err;
    name_ = MftName(a.Get());
    if (Open(a.Get(), device, &err)) return true;
    tried += (tried.empty() ? "" : "; ") + name_ + ": " + err;
    Release();
    a->ShutdownObject();
  }
  name_.clear();
  *error = std::string(codec) + " encoders " + how + " (" + gpu + ") refused: " + tried;
  return false;
}

bool MfEncoder::Open(IMFActivate* act, ID3D11Device* device, std::string* error) {
  const EncoderConfig& c = c_;
  HRESULT hr = act->ActivateObject(IID_PPV_ARGS(&mft_));
  if (FAILED(hr)) { *error = Hr("ActivateObject", hr); return false; }

  ComPtr<IMFAttributes> attrs;
  if (SUCCEEDED(mft_->GetAttributes(&attrs))) {
    UINT32 is_async = 0;
    if (SUCCEEDED(attrs->GetUINT32(MF_TRANSFORM_ASYNC, &is_async)) && is_async) {
      attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
      async_ = true;
      mft_.As(&events_);
    }
    attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
  }

  hr = MFCreateDXGIDeviceManager(&reset_token_, &manager_);
  if (SUCCEEDED(hr)) hr = manager_->ResetDevice(device, reset_token_);
  if (SUCCEEDED(hr)) hr = mft_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(manager_.Get()));
  if (FAILED(hr)) { *error = Hr("SET_D3D_MANAGER", hr); return false; }

  mft_.As(&codec_);
  if (codec_) {
    SetBool(codec_.Get(), CODECAPI_AVLowLatencyMode, true);
    SetUi4(codec_.Get(), CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_CBR);
    SetUi4(codec_.Get(), CODECAPI_AVEncCommonMeanBitRate, ULONG(c.bitrate_kbps) * 1000);
    SetUi4(codec_.Get(), CODECAPI_AVEncCommonBufferSize, VbvBits(c.bitrate_kbps, c.fps));
    SetUi4(codec_.Get(), CODECAPI_AVEncMPVDefaultBPictureCount, 0);
    SetUi4(codec_.Get(), CODECAPI_AVEncMPVGOPSize, ULONG(c.fps) * 60);  // key frames on demand (TCP does not lose data)
    SetUi4(codec_.Get(), CODECAPI_AVEncCommonQualityVsSpeed, 33);       // favour speed
    if (c.min_qp > 0 && FAILED(SetUi4(codec_.Get(), CODECAPI_AVEncVideoMinQP, ULONG(c.min_qp))))
      name_ += " (no QP floor)";
  }

  ComPtr<IMFMediaType> ot;
  MFCreateMediaType(&ot);
  ot->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
  ot->SetGUID(MF_MT_SUBTYPE, c.hevc ? MFVideoFormat_HEVC : MFVideoFormat_H264);
  ot->SetUINT32(MF_MT_AVG_BITRATE, UINT32(c.bitrate_kbps) * 1000);
  MFSetAttributeSize(ot.Get(), MF_MT_FRAME_SIZE, c.width, c.height);
  MFSetAttributeRatio(ot.Get(), MF_MT_FRAME_RATE, c.fps, 1);
  MFSetAttributeRatio(ot.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
  ot->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
  const bool main10 = c.hevc && c.ten_bit;
  ot->SetUINT32(MF_MT_MPEG2_PROFILE, c.hevc ? (main10 ? eAVEncH265VProfile_Main_420_10 : eAVEncH265VProfile_Main_420_8)
                                            : eAVEncH264VProfile_High);
  ot->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
  ot->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
  hr = mft_->SetOutputType(0, ot.Get(), 0);
  if (FAILED(hr)) { *error = Hr("SetOutputType", hr); return false; }

  ComPtr<IMFMediaType> it;
  MFCreateMediaType(&it);
  it->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
  it->SetGUID(MF_MT_SUBTYPE, main10 ? MFVideoFormat_P010 : MFVideoFormat_NV12);
  MFSetAttributeSize(it.Get(), MF_MT_FRAME_SIZE, c.width, c.height);
  MFSetAttributeRatio(it.Get(), MF_MT_FRAME_RATE, c.fps, 1);
  MFSetAttributeRatio(it.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
  it->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
  hr = mft_->SetInputType(0, it.Get(), 0);
  if (FAILED(hr)) { *error = Hr("SetInputType", hr); return false; }

  ComPtr<IMFMediaType> cur;
  if (SUCCEEDED(mft_->GetOutputCurrentType(0, &cur))) {
    UINT32 n = 0;
    if (SUCCEEDED(cur->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &n)) && n) {
      header_.resize(n);
      cur->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, header_.data(), n, &n);
    }
  }
  mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
  mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
  streaming_ = true;
  return true;
}

bool MfEncoder::SetBitrate(int kbps) {
  c_.bitrate_kbps = kbps;
  if (!codec_) return false;
  const bool ok = SUCCEEDED(SetUi4(codec_.Get(), CODECAPI_AVEncCommonMeanBitRate, ULONG(kbps) * 1000));
  SetUi4(codec_.Get(), CODECAPI_AVEncCommonBufferSize, VbvBits(kbps, float(c_.fps)));
  return ok;
}

bool MfEncoder::Encode(ID3D11Texture2D* nv12, int64_t time_100ns, bool key_frame, std::vector<uint8_t>& out) {
  out.clear();
  if (!mft_) return false;
  if (key_frame && codec_) SetUi4(codec_.Get(), CODECAPI_AVEncVideoForceKeyFrame, 1);
  ComPtr<IMFMediaBuffer> buf;
  HRESULT hr = MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), nv12, 0, FALSE, &buf);
  if (FAILED(hr)) return false;
  ComPtr<IMF2DBuffer> b2;
  DWORD len = 0;
  if (SUCCEEDED(buf.As(&b2)) && SUCCEEDED(b2->GetContiguousLength(&len))) buf->SetCurrentLength(len);
  ComPtr<IMFSample> s;
  MFCreateSample(&s);
  s->AddBuffer(buf.Get());
  s->SetSampleTime(time_100ns);
  s->SetSampleDuration(10'000'000 / c_.fps);

  if (async_) {
    while (need_input_ == 0) {
      ComPtr<IMFMediaEvent> ev;
      if (FAILED(events_->GetEvent(0, &ev))) return false;
      MediaEventType t;
      ev->GetType(&t);
      if (t == METransformNeedInput) need_input_++;
      else if (t == METransformHaveOutput) { std::vector<uint8_t> late; PumpUntilOutput(late); }
    }
    need_input_--;
  }
  hr = mft_->ProcessInput(0, s.Get(), 0);
  if (FAILED(hr)) return false;
  return PumpUntilOutput(out);
}

bool MfEncoder::PumpUntilOutput(std::vector<uint8_t>& out) {
  for (;;) {
    if (async_) {
      ComPtr<IMFMediaEvent> ev;
      if (FAILED(events_->GetEvent(0, &ev))) return false;
      MediaEventType t;
      ev->GetType(&t);
      if (t == METransformNeedInput) { need_input_++; continue; }
      if (t != METransformHaveOutput) continue;
    }
    MFT_OUTPUT_STREAM_INFO info{};
    mft_->GetOutputStreamInfo(0, &info);
    MFT_OUTPUT_DATA_BUFFER db{};
    ComPtr<IMFSample> own;
    if (!(info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES))) {
      ComPtr<IMFMediaBuffer> mb;
      MFCreateMemoryBuffer(info.cbSize ? info.cbSize : 4 << 20, &mb);
      MFCreateSample(&own);
      own->AddBuffer(mb.Get());
      db.pSample = own.Get();
    }
    DWORD status = 0;
    HRESULT hr = mft_->ProcessOutput(0, 1, &db, &status);
    if (db.pEvents) db.pEvents->Release();
    if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) { if (!async_) return true; continue; }
    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
      ComPtr<IMFMediaType> t;
      if (SUCCEEDED(mft_->GetOutputAvailableType(0, 0, &t))) mft_->SetOutputType(0, t.Get(), 0);
      continue;
    }
    if (FAILED(hr)) return false;
    IMFSample* sample = db.pSample;
    ComPtr<IMFMediaBuffer> cb;
    if (sample && SUCCEEDED(sample->ConvertToContiguousBuffer(&cb))) {
      BYTE* p = nullptr;
      DWORD n = 0;
      if (SUCCEEDED(cb->Lock(&p, nullptr, &n))) {
        out.insert(out.end(), p, p + n);
        cb->Unlock();
      }
    }
    if (sample && !own) sample->Release();
    // Some encoders keep the parameter sets only in the media type: put them in front of key frames.
    const int kKeyParam = c_.hevc ? 32 : 7;   // VPS / SPS
    const int kIdr1 = c_.hevc ? 19 : 5, kIdr2 = c_.hevc ? 20 : 5;
    if (!header_.empty() && (HasNal(out, c_.hevc, kIdr1) || HasNal(out, c_.hevc, kIdr2)) && !HasNal(out, c_.hevc, kKeyParam))
      out.insert(out.begin(), header_.begin(), header_.end());
    dropped_bytes_ += StripNals(out, c_.hevc);
    return true;
  }
}

bool Nv12Converter::Init(ID3D11Device* device, ID3D11DeviceContext* ctx, int in_w, int in_h, DXGI_FORMAT in_format,
                         int out_w, int out_h, std::string* error, bool ten_bit) {
  (void)in_format;
  device_ = device;
  in_w_ = in_w; in_h_ = in_h; out_w_ = out_w; out_h_ = out_h;
  if (FAILED(device->QueryInterface(IID_PPV_ARGS(&vdev_))) || FAILED(ctx->QueryInterface(IID_PPV_ARGS(&vctx_)))) {
    *error = "the GPU has no D3D11 video processor";
    return false;
  }
  D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
  cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
  cd.InputFrameRate = {90, 1};
  cd.InputWidth = UINT(in_w);
  cd.InputHeight = UINT(in_h);
  cd.OutputFrameRate = {90, 1};
  cd.OutputWidth = UINT(out_w);
  cd.OutputHeight = UINT(out_h);
  cd.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
  HRESULT hr = vdev_->CreateVideoProcessorEnumerator(&cd, &venum_);
  if (SUCCEEDED(hr)) hr = vdev_->CreateVideoProcessor(venum_.Get(), 0, &vp_);
  if (FAILED(hr)) { *error = Hr("CreateVideoProcessor", hr); return false; }
  D3D11_TEXTURE2D_DESC td{};
  td.Width = UINT(out_w);
  td.Height = UINT(out_h);
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = ten_bit ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  hr = device->CreateTexture2D(&td, nullptr, &nv12_);
  if (FAILED(hr)) { *error = Hr(ten_bit ? "CreateTexture2D(P010)" : "CreateTexture2D(NV12)", hr); return false; }
  D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ov{};
  ov.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
  hr = vdev_->CreateVideoProcessorOutputView(nv12_.Get(), venum_.Get(), &ov, &out_view_);
  if (FAILED(hr)) { *error = Hr("CreateVideoProcessorOutputView", hr); return false; }
  D3D11_VIDEO_PROCESSOR_COLOR_SPACE in_cs{};   // full-range RGB
  D3D11_VIDEO_PROCESSOR_COLOR_SPACE out_cs{};  // BT.709 limited range
  out_cs.YCbCr_Matrix = 1;
  out_cs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
  vctx_->VideoProcessorSetStreamColorSpace(vp_.Get(), 0, &in_cs);
  vctx_->VideoProcessorSetOutputColorSpace(vp_.Get(), &out_cs);
  // P010: the DXGI colour spaces, which drivers honour there (the structure above is the 8-bit path's).
  Microsoft::WRL::ComPtr<ID3D11VideoContext1> v1;
  if (ten_bit && SUCCEEDED(vctx_.As(&v1))) {
    v1->VideoProcessorSetStreamColorSpace1(vp_.Get(), 0, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    v1->VideoProcessorSetOutputColorSpace1(vp_.Get(), DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
  }
  vctx_->VideoProcessorSetStreamFrameFormat(vp_.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
  vctx_->VideoProcessorSetStreamAutoProcessingMode(vp_.Get(), 0, FALSE);
  return true;
}

ID3D11Texture2D* Nv12Converter::Convert(ID3D11Texture2D* src, const RECT* src_rect) {
  D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC iv{};
  iv.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
  ComPtr<ID3D11VideoProcessorInputView> in_view;
  if (FAILED(vdev_->CreateVideoProcessorInputView(src, venum_.Get(), &iv, &in_view))) return nullptr;
  RECT full{0, 0, in_w_, in_h_};
  RECT dst{0, 0, out_w_, out_h_};
  vctx_->VideoProcessorSetStreamSourceRect(vp_.Get(), 0, TRUE, src_rect ? src_rect : &full);
  vctx_->VideoProcessorSetStreamDestRect(vp_.Get(), 0, TRUE, &dst);
  vctx_->VideoProcessorSetOutputTargetRect(vp_.Get(), TRUE, &dst);
  vctx_->VideoProcessorSetStreamRotation(vp_.Get(), 0, rotation_ != D3D11_VIDEO_PROCESSOR_ROTATION_IDENTITY, rotation_);
  D3D11_VIDEO_PROCESSOR_STREAM st{};
  st.Enable = TRUE;
  st.pInputSurface = in_view.Get();
  if (FAILED(vctx_->VideoProcessorBlt(vp_.Get(), out_view_.Get(), 0, 1, &st))) return nullptr;
  return nv12_.Get();
}

}  // namespace newlink
