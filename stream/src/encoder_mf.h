// Hardware video encoder through Windows Media Foundation (the GPU vendor's encoder MFT: NVIDIA NVENC, AMD AMF,
// Intel Quick Sync), fed with D3D11 textures without leaving the GPU. Also converts RGBA eye textures to NV12 with the
// D3D11 video processor (fixed-function hardware, no shader pass).
#pragma once
#include <d3d11.h>
#include <mfidl.h>
#include <mftransform.h>
#include <strmif.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>
#include <vector>

#include "video_encoder.h"

namespace newlink {

class MfEncoder : public VideoEncoder {
 public:
  ~MfEncoder() override;
  // device must be created with D3D11_CREATE_DEVICE_VIDEO_SUPPORT and multithread protection on. Only the device's own
  // GPU's encoders are used (Candidates). The minimum QP is CODECAPI_AVEncVideoMinQP.
  bool Init(ID3D11Device* device, const EncoderConfig& c, std::string* error);
  // Whether the device's GPU has a hardware encoder for the codec (none for HEVC on older GPUs).
  static bool Available(ID3D11Device* device, bool hevc);
  bool Encode(ID3D11Texture2D* nv12, int64_t time_100ns, bool key_frame, std::vector<uint8_t>& out) override;
  bool SetBitrate(int kbps) override;
  std::string name() const override { return name_; }
  // Filler data the encoder made and NewLink dropped since the last call (StripNals), in bytes.
  size_t TakeDroppedBytes() override { size_t n = dropped_bytes_; dropped_bytes_ = 0; return n; }

 private:
  static std::vector<Microsoft::WRL::ComPtr<IMFActivate>> Candidates(ID3D11Device* device, bool hevc, std::string* how);
  bool Open(IMFActivate* act, ID3D11Device* device, std::string* error);
  void Release();
  bool PumpUntilOutput(std::vector<uint8_t>& out);
  bool streaming_ = false;   // BEGIN_STREAMING sent (ended in Release)
  Microsoft::WRL::ComPtr<IMFTransform> mft_;
  Microsoft::WRL::ComPtr<IMFDXGIDeviceManager> manager_;
  Microsoft::WRL::ComPtr<IMFMediaEventGenerator> events_;
  Microsoft::WRL::ComPtr<ICodecAPI> codec_;
  UINT reset_token_ = 0;
  bool async_ = false;
  int need_input_ = 0;
  EncoderConfig c_;
  std::string name_;
  size_t dropped_bytes_ = 0;
  std::vector<uint8_t> header_;  // VPS/SPS/PPS from the output type, prepended to key frames if missing
};

// RGBA (or BGRA) texture -> NV12 texture (P010 with ten_bit, for HEVC Main10) through ID3D11VideoProcessor, with
// optional source crop.
class Nv12Converter {
 public:
  bool Init(ID3D11Device* device, ID3D11DeviceContext* ctx, int in_w, int in_h, DXGI_FORMAT in_format, int out_w,
            int out_h, std::string* error, bool ten_bit = false);
  // Converts src (or the src_rect part of it) into the internal NV12 texture and returns it.
  ID3D11Texture2D* Convert(ID3D11Texture2D* src, const RECT* src_rect = nullptr);
  ID3D11Texture2D* output() const { return nv12_.Get(); }
  // Rotates the picture clockwise on the way (a rotated monitor's captured picture); in_w x in_h stays the source's
  // own size, out_w x out_h the rotated one's.
  void SetRotation(D3D11_VIDEO_PROCESSOR_ROTATION r) { rotation_ = r; }

 private:
  Microsoft::WRL::ComPtr<ID3D11VideoDevice> vdev_;
  Microsoft::WRL::ComPtr<ID3D11VideoContext> vctx_;
  Microsoft::WRL::ComPtr<ID3D11VideoProcessorEnumerator> venum_;
  Microsoft::WRL::ComPtr<ID3D11VideoProcessor> vp_;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> nv12_;
  Microsoft::WRL::ComPtr<ID3D11VideoProcessorOutputView> out_view_;
  ID3D11Device* device_ = nullptr;
  int in_w_ = 0, in_h_ = 0, out_w_ = 0, out_h_ = 0;
  D3D11_VIDEO_PROCESSOR_ROTATION rotation_ = D3D11_VIDEO_PROCESSOR_ROTATION_IDENTITY;
};

}  // namespace newlink
