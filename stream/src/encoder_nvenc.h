// NVIDIA's hardware encoder through its own API (NVENC), loaded from the display driver (nvEncodeAPI64.dll) at run
// time, so NewLink ships no NVIDIA binary. Media Foundation's NVIDIA encoder lists a region of interest but refuses to
// turn it on; NVENC takes a QP offset per coding tree block, which gives the foveated sharp zone more of the bitrate.
#pragma once
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "video_encoder.h"

namespace newlink {

class NvencEncoder : public VideoEncoder {
 public:
  NvencEncoder();
  ~NvencEncoder() override;
  // Fails (error says why) on other GPUs, or when the driver is too old for the NVENC API in third_party/nvenc.
  bool Init(ID3D11Device* device, const EncoderConfig& c, std::string* error);
  bool Encode(ID3D11Texture2D* frame, int64_t time_100ns, bool key_frame, std::vector<uint8_t>& out) override;
  bool SetBitrate(int kbps) override;
  std::string name() const override { return name_; }
  bool HasQualityZone() const override { return c_.hevc; }
  void SetZone(float x0, float y0, float x1, float y1) override;

  static bool IsNvidia(ID3D11Device* device);

 private:
  struct Api;
  void Release();
  bool Check(int status, const char* what, std::string* error);
  std::unique_ptr<Api> api_;
  HMODULE lib_ = nullptr;
  void* enc_ = nullptr;
  void* bitstream_ = nullptr;
  // Asynchronous mode: the encoder signals this event when a picture is done, and the bitstream is read after it,
  // so no NVENC call waits for the GPU (a synchronous lock held the device while the game loaded the GPU).
  HANDLE done_event_ = nullptr;
  std::map<ID3D11Texture2D*, void*> registered_;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx_;
  EncoderConfig c_;
  std::string name_;
  // QP map: one offset per 32 px coding tree block
  int map_w_ = 0, map_h_ = 0;
  std::vector<int8_t> qp_map_;
  float zone_[4] = {0, 0, 0, 0};
  bool zone_dirty_ = true;
};

}  // namespace newlink
