#include "encoder_d3d12.h"

#include <dxgi1_6.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace newlink {
namespace {

using Microsoft::WRL::ComPtr;

std::string HrText(HRESULT hr) {
  char b[16];
  std::snprintf(b, sizeof b, "0x%08lX", static_cast<unsigned long>(hr));
  return b;
}

// HEVC level_idc (30 x the level) of the D3D12 level enum.
int LevelIdc(D3D12_VIDEO_ENCODER_LEVELS_HEVC l) {
  static const int idc[] = {30, 60, 63, 90, 93, 120, 123, 150, 153, 156, 180, 183, 186};
  return int(l) >= 0 && int(l) < int(sizeof idc / sizeof idc[0]) ? idc[l] : 186;
}

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
  D3D12_RESOURCE_BARRIER b{};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  b.Transition.pResource = r;
  b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  b.Transition.StateBefore = from;
  b.Transition.StateAfter = to;
  return b;
}

// Buffer the CPU reads after the GPU wrote it (system memory, cached), so no copy queue is needed for the output.
ComPtr<ID3D12Resource> ReadableBuffer(ID3D12Device* d, UINT64 size) {
  D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_WRITE_BACK, D3D12_MEMORY_POOL_L0};
  D3D12_RESOURCE_DESC rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                         D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
  ComPtr<ID3D12Resource> r;
  if (FAILED(d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&r))))
    return nullptr;
  return r;
}

ComPtr<ID3D12Resource> GpuBuffer(ID3D12Device* d, UINT64 size) {
  D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                         D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
  ComPtr<ID3D12Resource> r;
  if (FAILED(d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&r))))
    return nullptr;
  return r;
}

ComPtr<ID3D12Resource> Texture(ID3D12Device* d, UINT w, UINT h, DXGI_FORMAT f, D3D12_HEAP_FLAGS flags) {
  D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC rd{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, 1, 1, f, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN};
  ComPtr<ID3D12Resource> r;
  if (FAILED(d->CreateCommittedResource(&hp, flags, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&r))))
    return nullptr;
  return r;
}

}  // namespace

D3d12Encoder::~D3d12Encoder() {
  if (queue_ && done_) WaitGpu(2000);
  if (done_event_) CloseHandle(done_event_);
}

bool D3d12Encoder::Fail(std::string* error, const std::string& what, HRESULT hr) {
  if (error) *error = "D3D12 encoder: " + what + (hr ? " (" + HrText(hr) + ")" : "");
  return false;
}

bool D3d12Encoder::Init(ID3D11Device* device, const EncoderConfig& c, std::string* error) {
  c_ = c;
  if (!c.hevc) return Fail(error, "H.264 is not supported, HEVC only", 0);
  if (c.width % 8 || c.height % 8) return Fail(error, "the picture size must be a multiple of 8", 0);
  d11_ = device;
  ComPtr<ID3D11Device5> d11_5;
  ComPtr<ID3D11DeviceContext> ctx;
  device->GetImmediateContext(&ctx);
  if (FAILED(device->QueryInterface(IID_PPV_ARGS(&d11_5))) || FAILED(ctx.As(&ctx11_)))
    return Fail(error, "Direct3D 11.4 fences are missing (Windows 10 1703 or later)", 0);

  // The D3D12 device on the D3D11 device's GPU.
  ComPtr<IDXGIDevice> dxgi;
  ComPtr<IDXGIAdapter> adapter;
  DXGI_ADAPTER_DESC ad{};
  HRESULT hr = device->QueryInterface(IID_PPV_ARGS(&dxgi));
  if (SUCCEEDED(hr)) hr = dxgi->GetAdapter(&adapter);
  if (SUCCEEDED(hr)) hr = adapter->GetDesc(&ad);
  if (FAILED(hr)) return Fail(error, "adapter of the D3D11 device", hr);
  hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev_));
  if (FAILED(hr)) return Fail(error, "no Direct3D 12 device", hr);
  if (FAILED(dev_.As(&vdev_))) return Fail(error, "no Direct3D 12 video encoding (ID3D12VideoDevice3)", 0);
  char gpu[128];
  std::snprintf(gpu, sizeof gpu, "%ls", ad.Description);
  name_ = std::string("D3D12 video encoding (") + gpu + ")";

  format_ = c.ten_bit ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
  profile_ = c.ten_bit ? D3D12_VIDEO_ENCODER_PROFILE_HEVC_MAIN10 : D3D12_VIDEO_ENCODER_PROFILE_HEVC_MAIN;
  if (!Configure(error)) return false;

  D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_VIDEO_ENCODE};
  if (FAILED(hr = dev_->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue_))) ||
      FAILED(hr = dev_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_VIDEO_ENCODE, IID_PPV_ARGS(&alloc_))) ||
      FAILED(hr = dev_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_VIDEO_ENCODE, alloc_.Get(), nullptr, IID_PPV_ARGS(&list_))))
    return Fail(error, "video encode queue", hr);
  list_->Close();
  if (FAILED(hr = dev_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&done_))))
    return Fail(error, "fence", hr);
  done_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);

  // Input texture and fence, shared with D3D11. The texture is made by D3D11 (NVIDIA refuses to open a D3D12 NV12
  // texture in D3D11), with the converter's own flags.
  D3D11_TEXTURE2D_DESC td{};
  td.Width = UINT(c.width);
  td.Height = UINT(c.height);
  td.MipLevels = td.ArraySize = 1;
  td.Format = format_;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
  HANDLE h = nullptr;
  ComPtr<IDXGIResource1> shared;
  hr = device->CreateTexture2D(&td, nullptr, &input11_);
  if (SUCCEEDED(hr)) hr = input11_.As(&shared);
  if (SUCCEEDED(hr)) hr = shared->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &h);
  if (SUCCEEDED(hr)) hr = dev_->OpenSharedHandle(h, IID_PPV_ARGS(&input_));
  if (h) CloseHandle(h);
  if (FAILED(hr)) return Fail(error, "input texture shared with D3D12", hr);
  h = nullptr;
  hr = dev_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence_));
  if (SUCCEEDED(hr)) hr = dev_->CreateSharedHandle(fence_.Get(), nullptr, GENERIC_ALL, nullptr, &h);
  if (SUCCEEDED(hr)) hr = d11_5->OpenSharedFence(h, IID_PPV_ARGS(&fence11_));
  if (h) CloseHandle(h);
  if (FAILED(hr)) return Fail(error, "fence shared with D3D11", hr);

  for (auto& r : recon_)
    if (!(r = Texture(dev_.Get(), UINT(c.width), UINT(c.height), format_, D3D12_HEAP_FLAG_NONE)))
      return Fail(error, "reference pictures", 0);
  D3D12_VIDEO_ENCODER_PROFILE_DESC pd{sizeof(profile_)};
  pd.pHEVCProfile = &profile_;
  D3D12_FEATURE_DATA_VIDEO_ENCODER_RESOURCE_REQUIREMENTS rr{0, D3D12_VIDEO_ENCODER_CODEC_HEVC, pd, format_,
                                                           {UINT(c.width), UINT(c.height)}};
  if (FAILED(hr = vdev_->CheckFeatureSupport(D3D12_FEATURE_VIDEO_ENCODER_RESOURCE_REQUIREMENTS, &rr, sizeof rr)) || !rr.IsSupported)
    return Fail(error, "resource requirements", hr);
  metadata_size_ = rr.MaxEncoderOutputMetadataBufferSize;
  // Room for a few seconds' worth of a frame, never less than 4 MB: an intra frame at a high bitrate is large.
  bitstream_size_ = std::max<UINT64>(4ull << 20, UINT64(c.bitrate_kbps) * 1000 / 8 / std::max(c.fps, 1) * 16);
  bitstream_size_ = (bitstream_size_ + 0xFFFF) & ~0xFFFFull;
  bitstream_ = ReadableBuffer(dev_.Get(), bitstream_size_);
  resolved_ = ReadableBuffer(dev_.Get(), 4096);
  metadata_ = GpuBuffer(dev_.Get(), std::max<UINT64>(metadata_size_, 256));
  if (!bitstream_ || !resolved_ || !metadata_) return Fail(error, "output buffers", 0);
  return true;
}

// Finds a configuration the driver takes: its own description of what it supports is not reliable (NVIDIA answers
// "unsupported" to D3D12_FEATURE_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT), so the encoder support query and the
// encoder's creation decide, trying the usual shapes from the most capable down.
bool D3d12Encoder::Configure(std::string* error) {
  D3D12_VIDEO_ENCODER_PROFILE_DESC pd{sizeof(profile_)};
  pd.pHEVCProfile = &profile_;
  D3D12_FEATURE_DATA_VIDEO_ENCODER_CODEC codec{0, D3D12_VIDEO_ENCODER_CODEC_HEVC};
  if (FAILED(vdev_->CheckFeatureSupport(D3D12_FEATURE_VIDEO_ENCODER_CODEC, &codec, sizeof codec)) || !codec.IsSupported)
    return Fail(error, "no HEVC encoding on this GPU", 0);
  D3D12_FEATURE_DATA_VIDEO_ENCODER_INPUT_FORMAT inf{0, D3D12_VIDEO_ENCODER_CODEC_HEVC, pd, format_};
  if (FAILED(vdev_->CheckFeatureSupport(D3D12_FEATURE_VIDEO_ENCODER_INPUT_FORMAT, &inf, sizeof inf)) || !inf.IsSupported)
    return Fail(error, c_.ten_bit ? "no HEVC Main10 from P010" : "no HEVC Main from NV12", 0);

  gop_ = {0, 1, 4};   // no periodic key frame, P frames only, picture order counts on 8 bits
  FillRateControl();
  using CF = D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_FLAGS;
  const CF amp = D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_FLAG_USE_ASYMETRIC_MOTION_PARTITION;
  const CF sao = D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_FLAG_ENABLE_SAO_FILTER;
  const CF ts = D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_FLAG_ENABLE_TRANSFORM_SKIPPING;
  const CF all_sets[] = {CF(amp | sao | ts), CF(amp | sao), CF(sao | ts), CF(sao), CF(amp), CF(0)};
  std::vector<CF> flag_sets(std::begin(all_sets), std::end(all_sets));
  const D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_CUSIZE max_cus[] = {
      D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_CUSIZE_32x32, D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_CUSIZE_64x64};
  const D3D12_VIDEO_ENCODER_PICTURE_RESOLUTION_DESC res{UINT(c_.width), UINT(c_.height)};
  std::string last = "no configuration accepted";
  for (auto max_cu : max_cus)
    for (int depth : {3, 2, 1, 0})
      for (CF flags : flag_sets) {
        D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC cfg{};
        // No loop filter across slices: the parameter sets say so (one slice per picture, so it changes nothing).
        cfg.ConfigurationFlags = CF(flags | D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_FLAG_DISABLE_LOOP_FILTER_ACROSS_SLICES);
        cfg.MinLumaCodingUnitSize = D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_CUSIZE_8x8;
        cfg.MaxLumaCodingUnitSize = max_cu;
        cfg.MinLumaTransformUnitSize = D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_TUSIZE_4x4;
        cfg.MaxLumaTransformUnitSize = D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_TUSIZE_32x32;
        cfg.max_transform_hierarchy_depth_inter = cfg.max_transform_hierarchy_depth_intra = UCHAR(depth);
        D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION cc{sizeof cfg};
        cc.pHEVCConfig = &cfg;
        D3D12_VIDEO_ENCODER_SEQUENCE_GOP_STRUCTURE gs{sizeof gop_};
        gs.pHEVCGroupOfPictures = &gop_;
        D3D12_VIDEO_ENCODER_LEVEL_TIER_CONSTRAINTS_HEVC lvl{};
        D3D12_VIDEO_ENCODER_PROFILE_HEVC sprof{};
        D3D12_FEATURE_DATA_VIDEO_ENCODER_RESOLUTION_SUPPORT_LIMITS lim{};
        D3D12_FEATURE_DATA_VIDEO_ENCODER_SUPPORT s{};
        s.Codec = D3D12_VIDEO_ENCODER_CODEC_HEVC;
        s.InputFormat = format_;
        s.CodecConfiguration = cc;
        s.CodecGopSequence = gs;
        s.RateControl = rc_;
        s.IntraRefresh = D3D12_VIDEO_ENCODER_INTRA_REFRESH_MODE_NONE;
        s.SubregionFrameEncoding = D3D12_VIDEO_ENCODER_FRAME_SUBREGION_LAYOUT_MODE_FULL_FRAME;
        s.ResolutionsListCount = 1;
        s.pResolutionList = &res;
        s.MaxReferenceFramesInDPB = 1;
        s.SuggestedProfile.DataSize = sizeof sprof;
        s.SuggestedProfile.pHEVCProfile = &sprof;
        s.SuggestedLevel.DataSize = sizeof lvl;
        s.SuggestedLevel.pHEVCLevelSetting = &lvl;
        s.pResolutionDependentSupport = &lim;
        HRESULT hr = vdev_->CheckFeatureSupport(D3D12_FEATURE_VIDEO_ENCODER_SUPPORT, &s, sizeof s);
        if (FAILED(hr) || !(s.SupportFlags & D3D12_VIDEO_ENCODER_SUPPORT_FLAG_GENERAL_SUPPORT_OK)) {
          if (s.ValidationFlags & (D3D12_VIDEO_ENCODER_VALIDATION_FLAG_RATE_CONTROL_MODE_NOT_SUPPORTED |
                                   D3D12_VIDEO_ENCODER_VALIDATION_FLAG_RATE_CONTROL_CONFIGURATION_NOT_SUPPORTED |
                                   D3D12_VIDEO_ENCODER_VALIDATION_FLAG_QPMAP_NOT_SUPPORTED |
                                   D3D12_VIDEO_ENCODER_VALIDATION_FLAG_RESOLUTION_NOT_SUPPORTED_IN_LIST |
                                   D3D12_VIDEO_ENCODER_VALIDATION_FLAG_INPUT_FORMAT_NOT_SUPPORTED))
            return Fail(error, "the GPU refuses this rate control, QP map or size (validation " + HrText(HRESULT(s.ValidationFlags)) + ")", 0);
          continue;
        }
        if (!(s.SupportFlags & D3D12_VIDEO_ENCODER_SUPPORT_FLAG_RATE_CONTROL_DELTA_QP_AVAILABLE) || lim.QPMapRegionPixelsSize == 0)
          return Fail(error, "no QP map on this GPU", 0);
        if (s.SupportFlags & D3D12_VIDEO_ENCODER_SUPPORT_FLAG_RECONSTRUCTED_FRAMES_REQUIRE_TEXTURE_ARRAYS)
          return Fail(error, "the GPU wants its reference pictures in a texture array (not done)", 0);
        D3D12_VIDEO_ENCODER_DESC ed{0, D3D12_VIDEO_ENCODER_FLAG_NONE, D3D12_VIDEO_ENCODER_CODEC_HEVC, pd, format_, cc,
                                    D3D12_VIDEO_ENCODER_MOTION_ESTIMATION_PRECISION_MODE_MAXIMUM};
        ComPtr<ID3D12VideoEncoder> enc;
        hr = vdev_->CreateVideoEncoder(&ed, IID_PPV_ARGS(&enc));
        if (FAILED(hr)) { last = "CreateVideoEncoder " + HrText(hr); continue; }
        D3D12_VIDEO_ENCODER_LEVEL_SETTING ls{sizeof lvl};
        ls.pHEVCLevelSetting = &lvl;
        D3D12_VIDEO_ENCODER_HEAP_DESC hd{0, D3D12_VIDEO_ENCODER_HEAP_FLAG_NONE, D3D12_VIDEO_ENCODER_CODEC_HEVC, pd, ls, 1, &res};
        ComPtr<ID3D12VideoEncoderHeap> heap;
        hr = vdev_->CreateVideoEncoderHeap(&hd, IID_PPV_ARGS(&heap));
        if (FAILED(hr)) { last = "CreateVideoEncoderHeap " + HrText(hr); continue; }
        encoder_ = enc;
        heap_ = heap;
        config_ = cfg;
        level_ = lvl;
        qp_block_ = lim.QPMapRegionPixelsSize;
        qp_w_ = (UINT(c_.width) + qp_block_ - 1) / qp_block_;
        qp_h_ = (UINT(c_.height) + qp_block_ - 1) / qp_block_;
        qp_map_.assign(size_t(qp_w_) * qp_h_, 0);

        hp_.width = c_.width;
        hp_.height = c_.height;
        hp_.main10 = c_.ten_bit;
        hp_.level_idc = LevelIdc(lvl.Level);
        hp_.log2_min_cb = 3;
        hp_.log2_max_cb = max_cu == D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_CUSIZE_64x64 ? 6 : 5;
        hp_.log2_min_tb = 2;
        hp_.log2_max_tb = 5;
        hp_.tb_depth_inter = hp_.tb_depth_intra = depth;
        hp_.amp = (flags & amp) != 0;
        hp_.sao = (flags & sao) != 0;
        hp_.transform_skip = (flags & ts) != 0;
        hp_.log2_max_poc_lsb = gop_.log2_max_pic_order_cnt_lsb_minus4 + 4;
        headers_ = HevcParameterSets(hp_);
        char b[160];
        std::snprintf(b, sizeof b, ", HEVC %s, coding blocks 8..%d, QP map in %u px blocks", c_.ten_bit ? "Main10" : "Main",
                      1 << hp_.log2_max_cb, qp_block_);
        name_ += b;
        return true;
      }
  return Fail(error, last, 0);
}

void D3d12Encoder::FillRateControl() {
  const UINT64 bps = UINT64(c_.bitrate_kbps) * 1000;
  const UINT fps = UINT(std::max(c_.fps, 1));
  cbr_ = {};
  cbr_.InitialQP = 0;
  cbr_.MinQP = UINT(std::clamp(c_.min_qp, 0, 51));
  cbr_.MaxQP = 51;
  cbr_.MaxFrameBitSize = 0;
  cbr_.TargetBitRate = bps;
  cbr_.VBVCapacity = bps * 2 / fps;   // two frames, as the Media Foundation encoder (VbvBits)
  cbr_.InitialVBVFullness = 0;
  cbr_.QualityVsSpeed = 0;   // the fastest (6 is the slowest on NVIDIA)
  rc_ = {};
  rc_.Mode = D3D12_VIDEO_ENCODER_RATE_CONTROL_MODE_CBR;
  rc_.Flags = D3D12_VIDEO_ENCODER_RATE_CONTROL_FLAG_ENABLE_DELTA_QP | D3D12_VIDEO_ENCODER_RATE_CONTROL_FLAG_ENABLE_VBV_SIZES |
              D3D12_VIDEO_ENCODER_RATE_CONTROL_FLAG_ENABLE_EXTENSION1_SUPPORT | D3D12_VIDEO_ENCODER_RATE_CONTROL_FLAG_ENABLE_QUALITY_VS_SPEED;
  if (cbr_.MinQP > 0) rc_.Flags |= D3D12_VIDEO_ENCODER_RATE_CONTROL_FLAG_ENABLE_QP_RANGE;
  rc_.ConfigParams.DataSize = sizeof cbr_;
  rc_.ConfigParams.pConfiguration_CBR1 = &cbr_;
  rc_.TargetFrameRate = {fps, 1};
}

bool D3d12Encoder::SetBitrate(int kbps) {
  if (kbps <= 0) return false;
  c_.bitrate_kbps = kbps;
  FillRateControl();
  rc_changed_ = true;
  return true;
}

void D3d12Encoder::SetZone(float x0, float y0, float x1, float y1) {
  if (x0 == zone_[0] && y0 == zone_[1] && x1 == zone_[2] && y1 == zone_[3]) return;
  zone_[0] = x0; zone_[1] = y0; zone_[2] = x1; zone_[3] = y1;
  zone_dirty_ = true;
}

void D3d12Encoder::BuildQpMap() {
  zone_dirty_ = false;
  BuildZoneQpMap(c_, zone_, int(qp_block_), int(qp_w_), int(qp_h_), qp_map_.data());
}

bool D3d12Encoder::WaitGpu(DWORD ms) {
  if (FAILED(queue_->Signal(done_.Get(), ++done_value_))) return false;
  if (done_->GetCompletedValue() >= done_value_) return true;
  if (FAILED(done_->SetEventOnCompletion(done_value_, done_event_))) return false;
  return WaitForSingleObject(done_event_, ms) == WAIT_OBJECT_0;
}

bool D3d12Encoder::Encode(ID3D11Texture2D* frame, int64_t, bool key_frame, std::vector<uint8_t>& out) {
  out.clear();
  if (!encoder_ || !frame) return false;
  // D3D11: copy the frame into the shared texture, then signal the shared fence (flushed, so D3D12 does not wait on
  // commands still in D3D11's buffer).
  ctx11_->CopyResource(input11_.Get(), frame);
  ctx11_->Signal(fence11_.Get(), ++fence_value_);
  ctx11_->Flush();
  if (FAILED(queue_->Wait(fence_.Get(), fence_value_))) return false;

  const bool idr = key_frame || !have_ref_;
  if (idr) poc_ = 0;
  if (zone_dirty_) BuildQpMap();
  ID3D12Resource* cur = recon_[cur_].Get();
  ID3D12Resource* ref = recon_[cur_ ^ 1].Get();

  D3D12_VIDEO_ENCODER_PROFILE_DESC pd{sizeof(profile_)};
  pd.pHEVCProfile = &profile_;
  UINT l0[1] = {0};
  UINT ref_sub[1] = {0};
  D3D12_VIDEO_ENCODER_REFERENCE_PICTURE_DESCRIPTOR_HEVC ref_desc{0, TRUE, FALSE, poc_ - 1, 0};
  D3D12_VIDEO_ENCODER_PICTURE_CONTROL_CODEC_DATA_HEVC pic{};
  pic.FrameType = idr ? D3D12_VIDEO_ENCODER_FRAME_TYPE_HEVC_IDR_FRAME : D3D12_VIDEO_ENCODER_FRAME_TYPE_HEVC_P_FRAME;
  pic.PictureOrderCountNumber = poc_;
  if (!idr) {
    pic.List0ReferenceFramesCount = 1;
    pic.pList0ReferenceFrames = l0;
    pic.ReferenceFramesReconPictureDescriptorsCount = 1;
    pic.pReferenceFramesReconPictureDescriptors = &ref_desc;
  }
  pic.QPMapValuesCount = UINT(qp_map_.size());
  pic.pRateControlQPMap = qp_map_.data();

  D3D12_VIDEO_ENCODER_ENCODEFRAME_INPUT_ARGUMENTS in{};
  in.SequenceControlDesc.Flags = rc_changed_ ? D3D12_VIDEO_ENCODER_SEQUENCE_CONTROL_FLAG_RATE_CONTROL_CHANGE
                                             : D3D12_VIDEO_ENCODER_SEQUENCE_CONTROL_FLAG_NONE;
  in.SequenceControlDesc.IntraRefreshConfig = {D3D12_VIDEO_ENCODER_INTRA_REFRESH_MODE_NONE, 0};
  in.SequenceControlDesc.RateControl = rc_;
  in.SequenceControlDesc.PictureTargetResolution = {UINT(c_.width), UINT(c_.height)};
  in.SequenceControlDesc.SelectedLayoutMode = D3D12_VIDEO_ENCODER_FRAME_SUBREGION_LAYOUT_MODE_FULL_FRAME;
  in.SequenceControlDesc.CodecGopSequence.DataSize = sizeof gop_;
  in.SequenceControlDesc.CodecGopSequence.pHEVCGroupOfPictures = &gop_;
  in.PictureControlDesc.Flags = D3D12_VIDEO_ENCODER_PICTURE_CONTROL_FLAG_USED_AS_REFERENCE_PICTURE;
  in.PictureControlDesc.PictureControlCodecData.DataSize = sizeof pic;
  in.PictureControlDesc.PictureControlCodecData.pHEVCPicData = &pic;
  if (!idr) {
    in.PictureControlDesc.ReferenceFrames.NumTexture2Ds = 1;
    in.PictureControlDesc.ReferenceFrames.ppTexture2Ds = &ref;
    in.PictureControlDesc.ReferenceFrames.pSubresources = ref_sub;
  }
  in.pInputFrame = input_.Get();
  in.InputFrameSubresource = 0;
  D3D12_VIDEO_ENCODER_ENCODEFRAME_OUTPUT_ARGUMENTS outa{{bitstream_.Get(), 0}, {cur, 0}, {metadata_.Get(), 0}};

  if (FAILED(alloc_->Reset()) || FAILED(list_->Reset(alloc_.Get()))) return false;
  D3D12_RESOURCE_BARRIER b1[5] = {
      Transition(input_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_VIDEO_ENCODE_READ),
      Transition(cur, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_VIDEO_ENCODE_WRITE),
      Transition(bitstream_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_VIDEO_ENCODE_WRITE),
      Transition(metadata_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_VIDEO_ENCODE_WRITE),
      Transition(ref, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_VIDEO_ENCODE_READ)};
  list_->ResourceBarrier(idr ? 4 : 5, b1);
  list_->EncodeFrame(encoder_.Get(), heap_.Get(), &in, &outa);
  D3D12_RESOURCE_BARRIER b2[2] = {
      Transition(metadata_.Get(), D3D12_RESOURCE_STATE_VIDEO_ENCODE_WRITE, D3D12_RESOURCE_STATE_VIDEO_ENCODE_READ),
      Transition(resolved_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_VIDEO_ENCODE_WRITE)};
  list_->ResourceBarrier(2, b2);
  D3D12_VIDEO_ENCODER_RESOLVE_METADATA_INPUT_ARGUMENTS ri{D3D12_VIDEO_ENCODER_CODEC_HEVC, pd, format_,
                                                          {UINT(c_.width), UINT(c_.height)}, {metadata_.Get(), 0}};
  D3D12_VIDEO_ENCODER_RESOLVE_METADATA_OUTPUT_ARGUMENTS ro{{resolved_.Get(), 0}};
  list_->ResolveEncoderOutputMetadata(&ri, &ro);
  D3D12_RESOURCE_BARRIER b3[6] = {
      Transition(input_.Get(), D3D12_RESOURCE_STATE_VIDEO_ENCODE_READ, D3D12_RESOURCE_STATE_COMMON),
      Transition(cur, D3D12_RESOURCE_STATE_VIDEO_ENCODE_WRITE, D3D12_RESOURCE_STATE_COMMON),
      Transition(bitstream_.Get(), D3D12_RESOURCE_STATE_VIDEO_ENCODE_WRITE, D3D12_RESOURCE_STATE_COMMON),
      Transition(metadata_.Get(), D3D12_RESOURCE_STATE_VIDEO_ENCODE_READ, D3D12_RESOURCE_STATE_COMMON),
      Transition(resolved_.Get(), D3D12_RESOURCE_STATE_VIDEO_ENCODE_WRITE, D3D12_RESOURCE_STATE_COMMON),
      Transition(ref, D3D12_RESOURCE_STATE_VIDEO_ENCODE_READ, D3D12_RESOURCE_STATE_COMMON)};
  list_->ResourceBarrier(idr ? 5 : 6, b3);
  if (FAILED(list_->Close())) return false;
  ID3D12CommandList* lists[] = {list_.Get()};
  queue_->ExecuteCommandLists(1, lists);
  rc_changed_ = false;
  if (!WaitGpu(1000)) return false;
  D3D12_VIDEO_ENCODER_OUTPUT_METADATA md{};
  {
    void* p = nullptr;
    D3D12_RANGE r{0, sizeof md};
    if (FAILED(resolved_->Map(0, &r, &p))) return false;
    std::memcpy(&md, p, sizeof md);
    D3D12_RANGE none{0, 0};
    resolved_->Unmap(0, &none);
  }
  if (md.EncodeErrorFlags || md.EncodedBitstreamWrittenBytesCount == 0 || md.EncodedBitstreamWrittenBytesCount > bitstream_size_) {
    have_ref_ = false;   // start again from a key frame
    return false;
  }
  const size_t n = size_t(md.EncodedBitstreamWrittenBytesCount);
  if (idr) out = headers_;
  const size_t at = out.size();
  out.resize(at + n);
  {
    void* p = nullptr;
    D3D12_RANGE r{0, n};
    if (FAILED(bitstream_->Map(0, &r, &p))) { out.clear(); return false; }
    std::memcpy(out.data() + at, p, n);
    D3D12_RANGE none{0, 0};
    bitstream_->Unmap(0, &none);
  }
  have_ref_ = true;
  cur_ ^= 1;
  ++poc_;
  return true;
}

}  // namespace newlink
