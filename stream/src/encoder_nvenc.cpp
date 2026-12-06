#include "encoder_nvenc.h"

#include <dxgi.h>
#include <nvEncodeAPI.h>

#include <algorithm>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace newlink {

struct NvencEncoder::Api {
  NV_ENCODE_API_FUNCTION_LIST f{};
  NV_ENC_INITIALIZE_PARAMS init{};
  NV_ENC_CONFIG cfg{};
};

namespace {

constexpr UINT kNvidia = 0x10DE;
constexpr int kCtb = 32;   // HEVC coding tree block: the QP map's granularity

// Same rate control buffer as the Media Foundation encoder (encoder_mf.cpp VbvBits): two frames at the mean bitrate.
uint32_t VbvBits(int kbps, int fps) { return uint32_t(double(kbps) * 1000.0 * 2.0 / double(fps > 1 ? fps : 90)); }

void SetRate(NV_ENC_RC_PARAMS& rc, int kbps, int fps) {
  rc.rateControlMode = NV_ENC_PARAMS_RC_CBR;
  rc.averageBitRate = uint32_t(kbps) * 1000;
  rc.maxBitRate = rc.averageBitRate;
  rc.vbvBufferSize = VbvBits(kbps, fps);
  rc.vbvInitialDelay = rc.vbvBufferSize;
}

// BT.709, limited range: what the D3D11 video processor writes and the headset decodes (as with Media Foundation).
template <typename Vui>
void Bt709(Vui& v) {
  v.videoSignalTypePresentFlag = 1;
  v.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
  v.videoFullRangeFlag = 0;
  v.colourDescriptionPresentFlag = 1;
  v.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
  v.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
  v.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT709;
}

GUID PresetGuid(int p) {
  switch (p) {
    case 1: return NV_ENC_PRESET_P1_GUID;
    case 2: return NV_ENC_PRESET_P2_GUID;
    case 3: return NV_ENC_PRESET_P3_GUID;
    case 4: return NV_ENC_PRESET_P4_GUID;
    case 5: return NV_ENC_PRESET_P5_GUID;
    case 6: return NV_ENC_PRESET_P6_GUID;
    default: return NV_ENC_PRESET_P7_GUID;
  }
}

}  // namespace

bool NvencEncoder::IsNvidia(ID3D11Device* device) {
  ComPtr<IDXGIDevice> dxgi;
  ComPtr<IDXGIAdapter> adapter;
  DXGI_ADAPTER_DESC ad{};
  return device && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) && SUCCEEDED(dxgi->GetAdapter(&adapter)) &&
         SUCCEEDED(adapter->GetDesc(&ad)) && ad.VendorId == kNvidia;
}

NvencEncoder::NvencEncoder() = default;
NvencEncoder::~NvencEncoder() { Release(); }

bool NvencEncoder::Check(int status, const char* what, std::string* error) {
  if (status == NV_ENC_SUCCESS) return true;
  if (error) {
    *error = std::string(what) + " failed (NVENC status " + std::to_string(status) + ")";
    if (enc_ && api_ && api_->f.nvEncGetLastErrorString) {
      const char* last = api_->f.nvEncGetLastErrorString(enc_);
      if (last && *last) *error += ": " + std::string(last);
    }
  }
  return false;
}

bool NvencEncoder::Init(ID3D11Device* device, const EncoderConfig& c, std::string* error) {
  Release();
  c_ = c;
  if (!IsNvidia(device)) { *error = "not an NVIDIA GPU"; return false; }
  // The display driver's copy, from System32 only.
  lib_ = LoadLibraryExW(L"nvEncodeAPI64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!lib_) { *error = "nvEncodeAPI64.dll not found (NVIDIA driver)"; return false; }
  using GetMax = NVENCSTATUS(NVENCAPI*)(uint32_t*);
  using Create = NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*);
  auto get_max = reinterpret_cast<GetMax>(GetProcAddress(lib_, "NvEncodeAPIGetMaxSupportedVersion"));
  auto create = reinterpret_cast<Create>(GetProcAddress(lib_, "NvEncodeAPICreateInstance"));
  if (!get_max || !create) { *error = "nvEncodeAPI64.dll has no NVENC entry points"; return false; }
  uint32_t max = 0;
  get_max(&max);
  const uint32_t need = (NVENCAPI_MAJOR_VERSION << 4) | NVENCAPI_MINOR_VERSION;
  if (max < need) {
    *error = "the NVIDIA driver is too old for NVENC API " + std::to_string(NVENCAPI_MAJOR_VERSION) + "." +
             std::to_string(NVENCAPI_MINOR_VERSION) + " (update the driver)";
    return false;
  }
  api_ = std::make_unique<Api>();
  api_->f.version = NV_ENCODE_API_FUNCTION_LIST_VER;
  if (!Check(create(&api_->f), "NvEncodeAPICreateInstance", error)) return false;
  NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS open{};
  open.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
  open.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
  open.device = device;
  open.apiVersion = NVENCAPI_VERSION;
  if (!Check(api_->f.nvEncOpenEncodeSessionEx(&open, &enc_), "open session", error)) { enc_ = nullptr; return false; }
  device->GetImmediateContext(&ctx_);

  const bool ten = c.hevc && c.ten_bit;
  const GUID codec = c.hevc ? NV_ENC_CODEC_HEVC_GUID : NV_ENC_CODEC_H264_GUID;
  // P1, the fastest, by default: on an RTX 4070 laptop GPU, P3 and P5 took 2.5 and 3 times as long (5 and 7 ms a
  // 1792 px frame) for at most 0.2 dB more. encoderPreset in driver-settings.txt overrides it.
  const int preset = std::clamp(c.nvenc_preset, 1, 7);
  NV_ENC_PRESET_CONFIG pc{};
  pc.version = NV_ENC_PRESET_CONFIG_VER;
  pc.presetCfg.version = NV_ENC_CONFIG_VER;
  if (!Check(api_->f.nvEncGetEncodePresetConfigEx(enc_, codec, PresetGuid(preset), NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY,
                                                   &pc),
             "preset", error))
    return false;
  NV_ENC_CONFIG& cfg = api_->cfg;
  cfg = pc.presetCfg;
  cfg.version = NV_ENC_CONFIG_VER;
  cfg.profileGUID = c.hevc ? (ten ? NV_ENC_HEVC_PROFILE_MAIN10_GUID : NV_ENC_HEVC_PROFILE_MAIN_GUID)
                           : NV_ENC_H264_PROFILE_HIGH_GUID;
  cfg.gopLength = NVENC_INFINITE_GOPLENGTH;   // key frames on demand (TCP does not lose data)
  cfg.frameIntervalP = 1;                     // no B frames
  NV_ENC_RC_PARAMS& rc = cfg.rcParams;
  SetRate(rc, c.bitrate_kbps, c.fps);
  rc.zeroReorderDelay = 1;
  // One pass: the low latency presets add a quarter resolution first pass, which made head turns take 8 to 30 ms a
  // frame in a game (the picture changes most then) and left frames out.
  rc.multiPass = NV_ENC_MULTI_PASS_DISABLED;
  rc.enableLookahead = 0;
  if (c.min_qp > 0) {
    // Same reason as Media Foundation's floor: on a still view, CBR otherwise goes down to QP 0 and makes frames
    // that take the headset's decoder too long.
    rc.enableMinQP = 1;
    rc.minQP.qpInterP = rc.minQP.qpInterB = rc.minQP.qpIntra = uint32_t(c.min_qp);
  }
  if (c.hevc) {
    rc.qpMapMode = NV_ENC_QP_MAP_DELTA;   // all zeros (no zone): the rate control's own QP
    NV_ENC_CONFIG_HEVC& h = cfg.encodeCodecConfig.hevcConfig;
    h.idrPeriod = cfg.gopLength;
    h.repeatSPSPPS = 1;
    h.chromaFormatIDC = 1;
    h.pixelBitDepthMinus8 = ten ? 2 : 0;
    h.maxCUSize = NV_ENC_HEVC_CUSIZE_32x32;   // the QP map is per coding tree block
    Bt709(h.hevcVUIParameters);
  } else {
    NV_ENC_CONFIG_H264& h = cfg.encodeCodecConfig.h264Config;
    h.idrPeriod = cfg.gopLength;
    h.repeatSPSPPS = 1;
    h.chromaFormatIDC = 1;
    Bt709(h.h264VUIParameters);
  }
  NV_ENC_INITIALIZE_PARAMS& ip = api_->init;
  ip = {};
  ip.version = NV_ENC_INITIALIZE_PARAMS_VER;
  ip.encodeGUID = codec;
  ip.presetGUID = PresetGuid(preset);
  ip.encodeWidth = ip.darWidth = ip.maxEncodeWidth = uint32_t(c.width);
  ip.encodeHeight = ip.darHeight = ip.maxEncodeHeight = uint32_t(c.height);
  ip.frameRateNum = uint32_t(c.fps);
  ip.frameRateDen = 1;
  ip.enablePTD = 1;
  ip.encodeConfig = &cfg;
  ip.tuningInfo = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
  {
    NV_ENC_CAPS_PARAM cp{};
    cp.version = NV_ENC_CAPS_PARAM_VER;
    cp.capsToQuery = NV_ENC_CAPS_ASYNC_ENCODE_SUPPORT;
    int async = 0;
    if (api_->f.nvEncGetEncodeCaps(enc_, codec, &cp, &async) == NV_ENC_SUCCESS && async) ip.enableEncodeAsync = 1;
  }
  if (!Check(api_->f.nvEncInitializeEncoder(enc_, &ip), "initialize", error)) return false;
  if (ip.enableEncodeAsync) {
    done_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    NV_ENC_EVENT_PARAMS ev{};
    ev.version = NV_ENC_EVENT_PARAMS_VER;
    ev.completionEvent = done_event_;
    if (!done_event_ || !Check(api_->f.nvEncRegisterAsyncEvent(enc_, &ev), "completion event", error)) {
      if (done_event_) CloseHandle(done_event_);
      done_event_ = nullptr;
      return false;
    }
  }
  NV_ENC_CREATE_BITSTREAM_BUFFER bb{};
  bb.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
  if (!Check(api_->f.nvEncCreateBitstreamBuffer(enc_, &bb), "bitstream buffer", error)) return false;
  bitstream_ = bb.bitstreamBuffer;
  map_w_ = (c.width + kCtb - 1) / kCtb;
  map_h_ = (c.height + kCtb - 1) / kCtb;
  qp_map_.assign(size_t(map_w_) * size_t(map_h_), 0);
  zone_dirty_ = true;
  name_ = std::string("NVIDIA NVENC ") + (c.hevc ? (ten ? "HEVC Main10" : "HEVC") : "H.264") + " P" +
          std::to_string(preset) + (done_event_ ? ", async" : "");
  return true;
}

void NvencEncoder::SetZone(float x0, float y0, float x1, float y1) {
  if (x0 == zone_[0] && y0 == zone_[1] && x1 == zone_[2] && y1 == zone_[3]) return;
  zone_[0] = x0; zone_[1] = y0; zone_[2] = x1; zone_[3] = y1;
  zone_dirty_ = true;
}

bool NvencEncoder::Encode(ID3D11Texture2D* frame, int64_t time_100ns, bool key_frame, std::vector<uint8_t>& out) {
  out.clear();
  if (!enc_ || !frame) return false;
  auto& f = api_->f;
  void* reg = nullptr;
  auto it = registered_.find(frame);
  if (it != registered_.end()) {
    reg = it->second;
  } else {
    D3D11_TEXTURE2D_DESC d{};
    frame->GetDesc(&d);
    NV_ENC_REGISTER_RESOURCE r{};
    r.version = NV_ENC_REGISTER_RESOURCE_VER;
    r.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
    r.width = d.Width;
    r.height = d.Height;
    r.resourceToRegister = frame;
    r.bufferFormat = d.Format == DXGI_FORMAT_P010 ? NV_ENC_BUFFER_FORMAT_YUV420_10BIT : NV_ENC_BUFFER_FORMAT_NV12;
    r.bufferUsage = NV_ENC_INPUT_IMAGE;
    if (f.nvEncRegisterResource(enc_, &r) != NV_ENC_SUCCESS) return false;
    reg = r.registeredResource;
    registered_[frame] = reg;
  }
  ctx_->Flush();   // the colour conversion into the frame runs before the encoder reads it
  NV_ENC_MAP_INPUT_RESOURCE m{};
  m.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
  m.registeredResource = reg;
  if (f.nvEncMapInputResource(enc_, &m) != NV_ENC_SUCCESS) return false;

  NV_ENC_PIC_PARAMS pp{};
  pp.version = NV_ENC_PIC_PARAMS_VER;
  pp.inputWidth = uint32_t(c_.width);
  pp.inputHeight = uint32_t(c_.height);
  pp.inputBuffer = m.mappedResource;
  pp.bufferFmt = m.mappedBufferFmt;
  pp.outputBitstream = bitstream_;
  pp.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
  pp.inputTimeStamp = uint64_t(time_100ns);
  if (key_frame) pp.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
  if (c_.hevc) {
    if (zone_dirty_) {
      BuildZoneQpMap(c_, zone_, kCtb, map_w_, map_h_, qp_map_.data());
      zone_dirty_ = false;
    }
    pp.qpDeltaMap = qp_map_.data();
    pp.qpDeltaMapSize = uint32_t(qp_map_.size());
  }
  pp.completionEvent = done_event_;
  bool ok = f.nvEncEncodePicture(enc_, &pp) == NV_ENC_SUCCESS;
  if (ok && done_event_) ok = WaitForSingleObject(done_event_, 1000) == WAIT_OBJECT_0;
  if (ok) {
    NV_ENC_LOCK_BITSTREAM lb{};
    lb.version = NV_ENC_LOCK_BITSTREAM_VER;
    lb.outputBitstream = bitstream_;
    ok = f.nvEncLockBitstream(enc_, &lb) == NV_ENC_SUCCESS;
    if (ok) {
      const uint8_t* p = static_cast<const uint8_t*>(lb.bitstreamBufferPtr);
      out.assign(p, p + lb.bitstreamSizeInBytes);
      f.nvEncUnlockBitstream(enc_, bitstream_);
    }
  }
  f.nvEncUnmapInputResource(enc_, m.mappedResource);
  return ok && !out.empty();
}

bool NvencEncoder::SetBitrate(int kbps) {
  if (!enc_) return false;
  SetRate(api_->cfg.rcParams, kbps, c_.fps);
  NV_ENC_RECONFIGURE_PARAMS rp{};
  rp.version = NV_ENC_RECONFIGURE_PARAMS_VER;
  rp.reInitEncodeParams = api_->init;
  rp.reInitEncodeParams.encodeConfig = &api_->cfg;
  if (api_->f.nvEncReconfigureEncoder(enc_, &rp) != NV_ENC_SUCCESS) return false;
  c_.bitrate_kbps = kbps;
  return true;
}

void NvencEncoder::Release() {
  if (enc_ && api_) {
    for (auto& r : registered_) api_->f.nvEncUnregisterResource(enc_, r.second);
    if (bitstream_) api_->f.nvEncDestroyBitstreamBuffer(enc_, bitstream_);
    if (done_event_) {
      NV_ENC_EVENT_PARAMS ev{};
      ev.version = NV_ENC_EVENT_PARAMS_VER;
      ev.completionEvent = done_event_;
      api_->f.nvEncUnregisterAsyncEvent(enc_, &ev);
    }
    api_->f.nvEncDestroyEncoder(enc_);
  }
  registered_.clear();
  if (done_event_) CloseHandle(done_event_);
  done_event_ = nullptr;
  bitstream_ = nullptr;
  enc_ = nullptr;
  ctx_.Reset();
  api_.reset();
  if (lib_) FreeLibrary(lib_);
  lib_ = nullptr;
  name_.clear();
}

}  // namespace newlink
