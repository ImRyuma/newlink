// What the streaming server needs from a hardware video encoder. Implementations: MfEncoder (Media Foundation, the GPU
// vendor's encoder MFT), NvencEncoder (NVIDIA's own API) and D3d12Encoder (Direct3D 12 video encoding). The last two
// vary the quality across the picture with a QP map.
#pragma once
#include <d3d11.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace newlink {

struct EncoderConfig {
  int width = 1472, height = 1472;
  int fps = 90;
  int bitrate_kbps = 60000;
  bool hevc = true;
  // Lowest quantizer the encoder may use (0: the encoder's own). See server.h min_qp.
  int min_qp = 0;
  // HEVC Main10 from P010 input (the converter's ten_bit): smoother gradients in dark scenes, at the same encoding
  // cost. Ignored for H.264.
  bool ten_bit = false;
  // Encoders with a QP map (HasQualityZone): quantizer offsets of the sharp zone and of the picture's borders (SetZone). Negative: more detail.
  int zone_qp = -4, edge_qp = 6;
  // NVENC preset, 1 (fastest) to 7 (best quality). Ignored by the other encoders.
  int nvenc_preset = 1;
};

class VideoEncoder {
 public:
  virtual ~VideoEncoder() = default;
  // Encodes one NV12 (P010 with ten_bit) texture of width x height. Output: Annex-B access unit, parameter sets
  // included on key frames.
  virtual bool Encode(ID3D11Texture2D* frame, int64_t time_100ns, bool key_frame, std::vector<uint8_t>& out) = 0;
  virtual bool SetBitrate(int kbps) = 0;   // during encoding (adaptive bitrate); false if the encoder refused it
  virtual std::string name() const = 0;
  // Filler data the encoder made and NewLink dropped since the last call, in bytes.
  virtual size_t TakeDroppedBytes() { return 0; }
  // Whether the encoder can spend more bits in one zone of the picture (SetZone).
  virtual bool HasQualityZone() const { return false; }
  // The sharp zone of the next frames, in fractions of the picture (x from the left, y from the top). An empty zone
  // (x1 <= x0) turns it off: the same quality everywhere.
  virtual void SetZone(float x0, float y0, float x1, float y1) {}
};

// The QP map of a sharp zone (SetZone: x0, y0, x1, y1 in fractions of the picture): zone_qp inside it, edge_qp from a
// quarter of the picture away from it, linear in between, 0 everywhere when the zone is empty. One value per block of
// block pixels, map_w x map_h blocks in raster order.
inline void BuildZoneQpMap(const EncoderConfig& c, const float zone[4], int block, int map_w, int map_h, int8_t* map) {
  const bool on = zone[2] > zone[0] && zone[3] > zone[1];
  for (int by = 0; by < map_h; ++by)
    for (int bx = 0; bx < map_w; ++bx) {
      int q = 0;
      if (on) {
        const float u = (bx + 0.5f) * block / float(c.width), v = (by + 0.5f) * block / float(c.height);
        const float dx = std::max({zone[0] - u, u - zone[2], 0.0f}), dy = std::max({zone[1] - v, v - zone[3], 0.0f});
        const float t = std::min(1.0f, std::max(dx, dy) / 0.25f);
        q = int(std::lround(c.zone_qp + (c.edge_qp - c.zone_qp) * t));
      }
      map[size_t(by) * size_t(map_w) + size_t(bx)] = int8_t(std::clamp(q, -51, 51));
    }
}

}  // namespace newlink
