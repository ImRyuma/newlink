// HEVC parameter sets (VPS, SPS, PPS) for encoders that only write slices, like Direct3D 12 video encoding. The
// values must match the encoder's configuration (D3d12Encoder sets both from one HevcHeaderParams).
#pragma once
#include <cstdint>
#include <vector>

namespace newlink {

struct HevcHeaderParams {
  int width = 0, height = 0;    // multiples of 8 (the smallest coding block)
  bool main10 = false;
  int level_idc = 153;          // 30 x the level (153: 5.1)
  int log2_min_cb = 3, log2_max_cb = 5;   // coding blocks 8..32
  int log2_min_tb = 2, log2_max_tb = 5;   // transform blocks 4..32
  int tb_depth_inter = 3, tb_depth_intra = 3;
  bool amp = true, sao = true;
  bool transform_skip = true;
  int log2_max_poc_lsb = 4;     // picture order counts wrap at 16
};

// Annex-B VPS, SPS and PPS, each with a 4-byte start code.
std::vector<uint8_t> HevcParameterSets(const HevcHeaderParams& p);

}  // namespace newlink
