// HEVC encoder through Direct3D 12 video encoding (ID3D12VideoEncoder), vendor-neutral like Media Foundation but with a
// per-block QP map: the sharp zone of foveated encoding gets more bits and the borders fewer, at the same bitrate.
// Fed with the D3D11 device's NV12/P010 textures: each frame is copied into a texture shared with D3D12, and a shared
// fence orders the copy before the encode. D3D12 writes slices only, so the parameter sets come from hevc_headers.
#pragma once
#include <d3d11_4.h>
#include <d3d12.h>
#include <d3d12video.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>
#include <vector>

#include "hevc_headers.h"
#include "video_encoder.h"

namespace newlink {

class D3d12Encoder : public VideoEncoder {
 public:
  ~D3d12Encoder() override;
  // device: the D3D11 device that makes the frames (multithread protection on). HEVC only. Fails (error says why) when
  // the GPU or its driver has no D3D12 HEVC encoding with a delta-QP map.
  bool Init(ID3D11Device* device, const EncoderConfig& c, std::string* error);
  bool Encode(ID3D11Texture2D* frame, int64_t time_100ns, bool key_frame, std::vector<uint8_t>& out) override;
  bool SetBitrate(int kbps) override;
  std::string name() const override { return name_; }
  bool HasQualityZone() const override { return true; }
  void SetZone(float x0, float y0, float x1, float y1) override;

 private:
  template <class T> using Com = Microsoft::WRL::ComPtr<T>;
  bool Fail(std::string* error, const std::string& what, HRESULT hr);
  bool Configure(std::string* error);
  void FillRateControl();
  void BuildQpMap();
  bool WaitGpu(DWORD ms);

  EncoderConfig c_;
  std::string name_;
  // D3D11 side
  Com<ID3D11Device> d11_;
  Com<ID3D11DeviceContext4> ctx11_;
  Com<ID3D11Texture2D> input11_;   // the shared input texture, D3D11's view
  Com<ID3D11Fence> fence11_;
  // D3D12 side
  Com<ID3D12Device> dev_;
  Com<ID3D12VideoDevice3> vdev_;
  Com<ID3D12CommandQueue> queue_;
  Com<ID3D12CommandAllocator> alloc_;
  Com<ID3D12VideoEncodeCommandList2> list_;
  Com<ID3D12Fence> fence_;          // shared with D3D11: the input copy is done
  Com<ID3D12Fence> done_;           // the encode is done
  HANDLE done_event_ = nullptr;
  UINT64 fence_value_ = 0, done_value_ = 0;
  Com<ID3D12VideoEncoder> encoder_;
  Com<ID3D12VideoEncoderHeap> heap_;
  Com<ID3D12Resource> input_, recon_[2], bitstream_, metadata_, resolved_;
  UINT64 bitstream_size_ = 0, metadata_size_ = 0;
  // Encoder configuration (also written into the parameter sets)
  DXGI_FORMAT format_ = DXGI_FORMAT_NV12;
  D3D12_VIDEO_ENCODER_PROFILE_HEVC profile_ = D3D12_VIDEO_ENCODER_PROFILE_HEVC_MAIN;
  D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC config_{};
  D3D12_VIDEO_ENCODER_LEVEL_TIER_CONSTRAINTS_HEVC level_{};
  D3D12_VIDEO_ENCODER_SEQUENCE_GOP_STRUCTURE_HEVC gop_{};
  D3D12_VIDEO_ENCODER_RATE_CONTROL_CBR1 cbr_{};
  D3D12_VIDEO_ENCODER_RATE_CONTROL rc_{};
  bool rc_changed_ = false;
  HevcHeaderParams hp_;
  std::vector<uint8_t> headers_;
  // Picture state
  UINT poc_ = 0;
  int cur_ = 0;          // recon_ index of the picture being made
  bool have_ref_ = false;
  // QP map: one signed offset per block of qp_block_ pixels
  UINT qp_block_ = 0, qp_w_ = 0, qp_h_ = 0;
  std::vector<INT8> qp_map_;
  float zone_[4] = {0, 0, 0, 0};
  bool zone_dirty_ = true;
};

}  // namespace newlink
