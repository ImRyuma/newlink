// One eye's video decoder for the receiver: a Media Foundation decoder MFT (H.264 or HEVC) on the D3D11 device of the
// OpenXR session, in low-latency mode. Access units arrive from the network thread (Submit); a thread of its own
// decodes them and copies each picture into a small ring of NV12 textures the renderer samples (Y and UV views).
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <d3d11.h>
#include <mfapi.h>
#include <mftransform.h>
#include <wrl/client.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../src/nl_protocol.h"

namespace nlr {

// Codecs the decoders of this PC take (bit 1 << nlp::Codec), found once.
uint32_t AvailableCodecs();

class VideoDecoder {
 public:
  static constexpr int kSlots = 4;
  struct Picture {
    uint32_t frame = 0;
    float pose[7] = {0, 0, 0, 1, 0, 0, 0};
    int64_t pose_time = 0;
    float fovea[2] = {0.5f, 0.5f};
    int64_t ready_ns = 0;   // steady clock, when the picture was copied
    int slot = -1;
  };

  ~VideoDecoder() { Stop(); }
  bool Start(ID3D11Device* device, IMFDXGIDeviceManager* manager, uint32_t codec, int width, int height,
             std::function<void(const std::string&)> log, std::function<void()> want_key_frame);
  void Stop();
  // Network thread. False: the access unit was dropped (the decoder fell behind or failed).
  bool Submit(const nlp::VideoHeader& h, const uint8_t* data, size_t size);
  // The pictures ready, oldest first (at most kSlots).
  std::vector<Picture> Ready();
  // The renderer reads this slot (-1: none): the decoder does not write into it.
  void Hold(int slot) { held_ = slot; }
  ID3D11ShaderResourceView* luma(int slot) const { return y_[slot].Get(); }
  ID3D11ShaderResourceView* chroma(int slot) const { return uv_[slot].Get(); }
  std::atomic<uint32_t> decoded{0};
  std::atomic<bool> ten_bit{false};   // the pictures are P010 (HEVC Main10), else NV12
  std::atomic<uint64_t> decode_ns_sum{0};

 private:
  struct Unit {
    nlp::VideoHeader h;
    std::vector<uint8_t> data;
    int64_t arrived_ns;
  };
  void Run();
  bool CreateMft(uint32_t codec);
  bool SetOutput();
  bool MakeTextures(DXGI_FORMAT format);
  bool Feed(Unit& u);
  bool Drain();
  void Log(const std::string& s) { if (log_) log_(s); }

  Microsoft::WRL::ComPtr<ID3D11Device> device_;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
  Microsoft::WRL::ComPtr<IMFDXGIDeviceManager> manager_;
  Microsoft::WRL::ComPtr<IMFTransform> mft_;
  bool provides_samples_ = false;
  int width_ = 0, height_ = 0;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> tex_[kSlots];
  Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> y_[kSlots], uv_[kSlots];
  DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
  std::vector<Microsoft::WRL::ComPtr<IUnknown>> retired_;
  std::function<void(const std::string&)> log_;
  std::function<void()> want_key_;
  std::thread thread_;
  std::atomic<bool> run_{false};
  std::mutex mu_;
  std::condition_variable cv_;
  std::deque<Unit> queue_;
  bool need_key_ = true;     // under mu_: drop until a key frame
  std::deque<Unit> in_flight_;   // decoder thread: headers of the units fed, matched by frame number
  std::vector<Picture> ready_;   // under mu_
  std::atomic<int> held_{-1};
  int next_slot_ = 0;
  int errors_ = 0;
};

}  // namespace nlr
