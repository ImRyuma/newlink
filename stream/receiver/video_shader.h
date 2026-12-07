// The receiver's video pass (HLSL, compiled at start): a full-screen triangle whose pixel shader undoes the edge
// compression (nl_protocol.h EdgeWarp::Forward, the headset app's Warp1) and converts BT.709 limited-range NV12 or P010
// (HEVC Main10; what NewLink's encoders send) to RGB. Shared with stream/tools/receiver_test.cpp.
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace nlr {

constexpr const char* kVideoShaders = R"(
Texture2D<float> Luma : register(t0);
Texture2D<float2> Chroma : register(t1);
SamplerState Bilinear : register(s0);
cbuffer Params : register(b0) {
  float4 warp;    // h, k, q, 1 / r; k = 0: not warped
  float4 fovea;   // centre zone x, y (0..1), border density e, 1: the target is sRGB (write linear values)
  float4 range;   // x: sample scale to 8-bit code values / 255 (P010: 10-bit codes in the high bits of 16)
};
void VS(uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD0) {
  float2 p = float2((id << 1) & 2, id & 2);
  uv = p;
  pos = float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
}
float Warp1(float x, float c) {
  float h = warp.x, k = warp.y, e = fovea.z;
  float s = x < c ? -1.0 : 1.0;
  float q = (e * k - k) / (2.0 * ((s > 0.0 ? 1.0 - c : c) - h));
  float d = abs(x - c), t = max(d - h, 0.0);
  float g = k * min(d, h) + k * t + q * t * t;
  return (k * h + k * (c - h) * (1.0 + e) * 0.5 + s * g) * warp.w;
}
float4 PS(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
  float2 p = warp.y > 0 ? float2(Warp1(uv.x, fovea.x), Warp1(uv.y, fovea.y)) : uv;
  float y = (Luma.Sample(Bilinear, p) * range.x - 16.0 / 255.0) * (255.0 / 219.0);
  float2 c = (Chroma.Sample(Bilinear, p) * range.x - 128.0 / 255.0) * (255.0 / 224.0);
  float3 rgb = saturate(float3(y + 1.5748 * c.y, y - 0.1873 * c.x - 0.4681 * c.y, y + 1.8556 * c.x));
  if (fovea.w > 0.5) rgb = rgb <= 0.04045 ? rgb / 12.92 : pow((rgb + 0.055) / 1.055, 2.4);
  return float4(rgb, 1);
}
)";

struct alignas(16) VideoParams {
  float warp[4];    // h, k, q, 1 / r (all 0 but the last: not warped)
  float fovea[4];   // centre zone x, y, border density, sRGB target
  float range[4] = {1, 0, 0, 0};   // sample scale: 1 for NV12, kP010Scale for P010
};
// P010 holds code v (0..1023) as v * 64 / 65535; BT.709 10-bit codes are the 8-bit ones times 4: v / 1020.
constexpr float kP010Scale = 65535.0f / (64.0f * 1020.0f);

}  // namespace nlr
