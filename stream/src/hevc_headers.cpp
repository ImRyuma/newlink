#include "hevc_headers.h"

namespace newlink {
namespace {

class Bits {
 public:
  void U(uint32_t v, int n) {
    for (int i = n - 1; i >= 0; --i) Bit((v >> i) & 1);
  }
  void Flag(bool b) { Bit(b ? 1 : 0); }
  void Ue(uint32_t v) {   // Exp-Golomb
    const uint64_t x = uint64_t(v) + 1;
    int len = 0;
    while ((x >> len) > 1) ++len;
    U(0, len);
    for (int i = len; i >= 0; --i) Bit(int((x >> i) & 1));
  }
  void Se(int32_t v) { Ue(v <= 0 ? uint32_t(-2 * int64_t(v)) : uint32_t(2 * int64_t(v) - 1)); }
  void Trailing() {
    Bit(1);
    while (n_) Bit(0);
  }
  const std::vector<uint8_t>& bytes() const { return b_; }

 private:
  void Bit(int v) {
    cur_ = uint8_t((cur_ << 1) | (v & 1));
    if (++n_ == 8) { b_.push_back(cur_); cur_ = 0; n_ = 0; }
  }
  std::vector<uint8_t> b_;
  uint8_t cur_ = 0;
  int n_ = 0;
};

// NAL unit with start code and emulation prevention bytes.
void Nal(std::vector<uint8_t>& out, int type, const std::vector<uint8_t>& rbsp) {
  const uint8_t head[] = {0, 0, 0, 1, uint8_t(type << 1), 1};
  out.insert(out.end(), head, head + sizeof head);
  int zeros = 0;
  for (uint8_t b : rbsp) {
    if (zeros >= 2 && b <= 3) { out.push_back(3); zeros = 0; }
    out.push_back(b);
    zeros = b == 0 ? zeros + 1 : 0;
  }
}

void ProfileTierLevel(Bits& w, const HevcHeaderParams& p) {
  const int profile = p.main10 ? 2 : 1;
  w.U(0, 2);         // general_profile_space
  w.Flag(false);     // general_tier_flag: Main tier
  w.U(uint32_t(profile), 5);
  for (int j = 0; j < 32; ++j) w.Flag(j == profile || (j == 2 && profile == 1));   // Main streams are Main10 too
  w.Flag(true);      // general_progressive_source_flag
  w.Flag(false);     // general_interlaced_source_flag
  w.Flag(false);     // general_non_packed_constraint_flag
  w.Flag(true);      // general_frame_only_constraint_flag
  w.U(0, 32);        // general_reserved_zero_43bits + general_inbld_flag: 44 bits
  w.U(0, 12);
  w.U(uint32_t(p.level_idc), 8);
}

}  // namespace

std::vector<uint8_t> HevcParameterSets(const HevcHeaderParams& p) {
  std::vector<uint8_t> out;
  {
    Bits w;
    w.U(0, 4);          // vps_video_parameter_set_id
    w.Flag(true);       // vps_base_layer_internal_flag
    w.Flag(true);       // vps_base_layer_available_flag
    w.U(0, 6);          // vps_max_layers_minus1
    w.U(0, 3);          // vps_max_sub_layers_minus1
    w.Flag(true);       // vps_temporal_id_nesting_flag
    w.U(0xFFFF, 16);
    ProfileTierLevel(w, p);
    w.Flag(true);       // vps_sub_layer_ordering_info_present_flag
    w.Ue(1);            // vps_max_dec_pic_buffering_minus1: one reference
    w.Ue(0);            // vps_max_num_reorder_pics
    w.Ue(0);            // vps_max_latency_increase_plus1
    w.U(0, 6);          // vps_max_layer_id
    w.Ue(0);            // vps_num_layer_sets_minus1
    w.Flag(false);      // vps_timing_info_present_flag
    w.Flag(false);      // vps_extension_flag
    w.Trailing();
    Nal(out, 32, w.bytes());
  }
  {
    Bits w;
    w.U(0, 4);          // sps_video_parameter_set_id
    w.U(0, 3);          // sps_max_sub_layers_minus1
    w.Flag(true);       // sps_temporal_id_nesting_flag
    ProfileTierLevel(w, p);
    w.Ue(0);            // sps_seq_parameter_set_id
    w.Ue(1);            // chroma_format_idc: 4:2:0
    w.Ue(uint32_t(p.width));
    w.Ue(uint32_t(p.height));
    w.Flag(false);      // conformance_window_flag
    w.Ue(p.main10 ? 2 : 0);   // bit_depth_luma_minus8
    w.Ue(p.main10 ? 2 : 0);   // bit_depth_chroma_minus8
    w.Ue(uint32_t(p.log2_max_poc_lsb - 4));
    w.Flag(true);       // sps_sub_layer_ordering_info_present_flag
    w.Ue(1);            // sps_max_dec_pic_buffering_minus1
    w.Ue(0);            // sps_max_num_reorder_pics
    w.Ue(0);            // sps_max_latency_increase_plus1
    w.Ue(uint32_t(p.log2_min_cb - 3));
    w.Ue(uint32_t(p.log2_max_cb - p.log2_min_cb));
    w.Ue(uint32_t(p.log2_min_tb - 2));
    w.Ue(uint32_t(p.log2_max_tb - p.log2_min_tb));
    w.Ue(uint32_t(p.tb_depth_inter));
    w.Ue(uint32_t(p.tb_depth_intra));
    w.Flag(false);      // scaling_list_enabled_flag
    w.Flag(p.amp);
    w.Flag(p.sao);
    w.Flag(false);      // pcm_enabled_flag
    w.Ue(0);            // num_short_term_ref_pic_sets: each slice header carries its own
    w.Flag(false);      // long_term_ref_pics_present_flag
    w.Flag(false);      // sps_temporal_mvp_enabled_flag
    w.Flag(false);      // strong_intra_smoothing_enabled_flag
    w.Flag(true);       // vui_parameters_present_flag
    w.Flag(false);      //   aspect_ratio_info_present_flag
    w.Flag(false);      //   overscan_info_present_flag
    w.Flag(true);       //   video_signal_type_present_flag
    w.U(5, 3);          //     video_format: unspecified
    w.Flag(false);      //     video_full_range_flag: 16-235, as the converter makes it
    w.Flag(true);       //     colour_description_present_flag
    w.U(1, 8);          //     colour_primaries: BT.709
    w.U(1, 8);          //     transfer_characteristics: BT.709
    w.U(1, 8);          //     matrix_coeffs: BT.709
    w.Flag(false);      //   chroma_loc_info_present_flag
    w.Flag(false);      //   neutral_chroma_indication_flag
    w.Flag(false);      //   field_seq_flag
    w.Flag(false);      //   frame_field_info_present_flag
    w.Flag(false);      //   default_display_window_flag
    w.Flag(false);      //   vui_timing_info_present_flag
    w.Flag(false);      //   bitstream_restriction_flag
    w.Flag(false);      // sps_extension_present_flag
    w.Trailing();
    Nal(out, 33, w.bytes());
  }
  {
    Bits w;
    w.Ue(0);            // pps_pic_parameter_set_id
    w.Ue(0);            // pps_seq_parameter_set_id
    w.Flag(false);      // dependent_slice_segments_enabled_flag
    w.Flag(false);      // output_flag_present_flag
    w.U(0, 3);          // num_extra_slice_header_bits
    w.Flag(false);      // sign_data_hiding_enabled_flag
    w.Flag(true);       // cabac_init_present_flag
    w.Ue(0);            // num_ref_idx_l0_default_active_minus1
    w.Ue(0);            // num_ref_idx_l1_default_active_minus1
    w.Se(0);            // init_qp_minus26
    w.Flag(false);      // constrained_intra_pred_flag
    w.Flag(p.transform_skip);
    w.Flag(true);       // cu_qp_delta_enabled_flag: the QP map and rate control change QP per block
    w.Ue(0);            // diff_cu_qp_delta_depth: one QP per coding tree block
    w.Se(0);            // pps_cb_qp_offset
    w.Se(0);            // pps_cr_qp_offset
    w.Flag(true);       // pps_slice_chroma_qp_offsets_present_flag
    w.Flag(false);      // weighted_pred_flag
    w.Flag(false);      // weighted_bipred_flag
    w.Flag(false);      // transquant_bypass_enabled_flag
    w.Flag(false);      // tiles_enabled_flag
    w.Flag(false);      // entropy_coding_sync_enabled_flag
    w.Flag(false);      // pps_loop_filter_across_slices_enabled_flag
    w.Flag(true);       // deblocking_filter_control_present_flag
    w.Flag(false);      //   deblocking_filter_override_enabled_flag
    w.Flag(false);      //   pps_deblocking_filter_disabled_flag
    w.Se(0);            //   pps_beta_offset_div2
    w.Se(0);            //   pps_tc_offset_div2
    w.Flag(false);      // pps_scaling_list_data_present_flag
    w.Flag(false);      // lists_modification_present_flag
    w.Ue(0);            // log2_parallel_merge_level_minus2
    w.Flag(false);      // slice_segment_header_extension_present_flag
    w.Flag(false);      // pps_extension_present_flag
    w.Trailing();
    Nal(out, 34, w.bytes());
  }
  return out;
}

}  // namespace newlink
