// SteamVR hand skeleton from tracked hands: the 26 joints of XR_EXT_hand_tracking (nlp::Hands) turned into the 31
// bones of SteamVR's skeletal input, relative to the controller pose SteamVR gets for that hand.
//
// SteamVR's bones 1..25 (wrist, then thumb and fingers from their metacarpal to their tip) are the same joints, in the
// same order, as OpenXR's joints 1..25; the five aux bones are the distal bones again, given from the root. Only the
// axes differ: an OpenXR joint has -Z along the bone towards the fingertip and +Y out of the back of the finger, while
// SteamVR's bones have their own axes. The rotation between the two is fixed for each bone and is worked out once from
// SteamVR's reference open hand (hand_pose.h): there, each bone runs towards its child joint, and the back of each
// finger is the side opposite to the way the finger bends (BuildHand).
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cmath>

#include "hand_pose.h"

namespace newlink {

constexpr int kTrackedHandJoints = 26;

// One OpenXR hand joint: orientation (x, y, z, w) and position, in tracking space.
struct HandJointPose {
  float q[4] = {0, 0, 0, 1};
  float p[3] = {0, 0, 0};
};

namespace hand_detail {

struct Q { float w = 1, x = 0, y = 0, z = 0; };
struct V { float x = 0, y = 0, z = 0; };

inline Q Mul(const Q& a, const Q& b) {
  return {a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z, a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
          a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x, a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w};
}
inline Q Conj(const Q& a) { return {a.w, -a.x, -a.y, -a.z}; }
inline V Rot(const Q& q, const V& v) {
  const Q r = Mul(Mul(q, {0, v.x, v.y, v.z}), Conj(q));
  return {r.x, r.y, r.z};
}
inline V Sub(const V& a, const V& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline V Add(const V& a, const V& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline V Scale(const V& a, float s) { return {a.x * s, a.y * s, a.z * s}; }
inline float Dot(const V& a, const V& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline V Cross(const V& a, const V& b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
inline V Norm(const V& a) {
  const float l = std::sqrt(Dot(a, a));
  return l > 1e-9f ? Scale(a, 1 / l) : V{0, 0, 1};
}
inline Q FromBone(const vr::HmdQuaternionf_t& q) { return {q.w, q.x, q.y, q.z}; }
inline V FromBone(const vr::HmdVector4_t& p) { return {p.v[0], p.v[1], p.v[2]}; }

// Rotation whose columns are the unit vectors x, y, z.
inline Q FromAxes(const V& x, const V& y, const V& z) {
  const float m00 = x.x, m10 = x.y, m20 = x.z, m01 = y.x, m11 = y.y, m21 = y.z, m02 = z.x, m12 = z.y, m22 = z.z;
  const float tr = m00 + m11 + m22;
  Q q;
  if (tr > 0) {
    const float s = std::sqrt(tr + 1) * 2;
    q = {s / 4, (m21 - m12) / s, (m02 - m20) / s, (m10 - m01) / s};
  } else if (m00 > m11 && m00 > m22) {
    const float s = std::sqrt(1 + m00 - m11 - m22) * 2;
    q = {(m21 - m12) / s, s / 4, (m01 + m10) / s, (m02 + m20) / s};
  } else if (m11 > m22) {
    const float s = std::sqrt(1 + m11 - m00 - m22) * 2;
    q = {(m02 - m20) / s, (m01 + m10) / s, s / 4, (m12 + m21) / s};
  } else {
    const float s = std::sqrt(1 + m22 - m00 - m11) * 2;
    q = {(m10 - m01) / s, (m02 + m20) / s, (m12 + m21) / s, s / 4};
  }
  return q;
}

// Parent of each of the 26 first bones (0 the root).
inline int Parent(int b) {
  if (b <= 1) return 0;
  if (b == 2 || b == 6 || b == 11 || b == 16 || b == 21) return 1;
  return b - 1;
}
inline bool IsTip(int b) { return b == 5 || b == 10 || b == 15 || b == 20 || b == 25; }
// First bone of the finger a bone belongs to (2 thumb, 6 index, 11 middle, 16 ring, 21 pinky); 1 for the wrist.
inline int FingerOf(int b) { return b >= 21 ? 21 : b >= 16 ? 16 : b >= 11 ? 11 : b >= 6 ? 6 : b >= 2 ? 2 : 1; }

struct Pose { Q q; V p; };

// Global transforms (from the root) of a 31-bone pose.
inline void Globals(const vr::VRBoneTransform_t* bones, Pose* g) {
  g[0] = {FromBone(bones[0].orientation), FromBone(bones[0].position)};
  for (int b = 1; b < 26; b++) {
    const Pose& p = g[Parent(b)];
    g[b] = {Mul(p.q, FromBone(bones[b].orientation)), Add(p.p, Rot(p.q, FromBone(bones[b].position)))};
  }
}

// Per hand: for bones 1..25, the rotation from the OpenXR joint's axes to the SteamVR bone's (global SteamVR bone
// rotation = joint rotation * to_bone[b]).
// aux[k]: the aux bone's rotation relative to its distal bone (identity on the right hand, a fixed turn on the left).
struct Axes { Q to_bone[26]; Q aux[5]; };

inline Axes MakeAxes(bool left) {
  vr::VRBoneTransform_t open[kHandBones];
  BuildHand(left, FingerCurl{}, open);
  Pose g[26];
  Globals(open, g);
  // Back of each finger: opposite to where its tip goes as it starts to bend.
  V back[26];
  const int firsts[5] = {2, 6, 11, 16, 21};
  for (int f = 0; f < 5; f++) {
    FingerCurl c;
    float* curls[5] = {&c.thumb, &c.index, &c.middle, &c.ring, &c.pinky};
    *curls[f] = 0.2f;
    vr::VRBoneTransform_t bent[kHandBones];
    BuildHand(left, c, bent);
    Pose gb[26];
    Globals(bent, gb);
    const int tip = firsts[f] + (f == 0 ? 3 : 4);
    back[firsts[f]] = Norm(Sub(g[tip].p, gb[tip].p));
  }
  back[1] = back[11];   // wrist: the back of the hand, as the middle finger's
  Axes a;
  const int distal[5] = {4, 9, 14, 19, 24};
  for (int k = 0; k < 5; k++) a.aux[k] = Mul(Conj(g[distal[k]].q), FromBone(open[26 + k].orientation));
  for (int b = 1; b < 26; b++) {
    // Along the bone, towards the fingertip.
    V along;
    if (b == 1) along = Sub(g[12].p, g[1].p);                        // wrist: towards the middle finger
    else if (IsTip(b)) along = Sub(g[b].p, g[b - 1].p);              // tip: as the distal bone
    else along = Sub(g[b + 1].p, g[b].p);
    const Q inv = Conj(g[b].q);
    const V z = Scale(Norm(Rot(inv, along)), -1);                     // OpenXR -Z towards the tip
    V y = Rot(inv, back[FingerOf(b)]);
    y = Norm(Sub(y, Scale(z, Dot(y, z))));                            // OpenXR +Y out of the back
    const V x = Cross(y, z);
    a.to_bone[b] = Conj(FromAxes(x, y, z));
  }
  return a;
}

inline const Axes& AxesFor(bool left) {
  static const Axes l = MakeAxes(true), r = MakeAxes(false);
  return left ? l : r;
}

}  // namespace hand_detail

// Fills out[kHandBones] from the tracked joints (OpenXR order) and the pose SteamVR has for the device (both in tracking
// space): bones relative to their parent, the root at the device pose.
inline void BuildTrackedHand(bool left, const float device_q[4], const float device_p[3],
                             const HandJointPose* joints, vr::VRBoneTransform_t* out) {
  using namespace hand_detail;
  const Axes& axes = AxesFor(left);
  Pose g[26];
  g[0] = {Q{device_q[3], device_q[0], device_q[1], device_q[2]}, V{device_p[0], device_p[1], device_p[2]}};
  for (int b = 1; b < 26; b++) {
    const HandJointPose& j = joints[b];
    g[b] = {Mul(Q{j.q[3], j.q[0], j.q[1], j.q[2]}, axes.to_bone[b]), V{j.p[0], j.p[1], j.p[2]}};
  }
  auto put = [&](int b, const Pose& parent, const Pose& child) {
    const Q inv = Conj(parent.q);
    const V p = Rot(inv, Sub(child.p, parent.p));
    const Q q = Mul(inv, child.q);
    out[b].position = {{p.x, p.y, p.z, 1}};
    out[b].orientation = {q.w, q.x, q.y, q.z};
  };
  out[0].position = {{0, 0, 0, 1}};
  out[0].orientation = {1, 0, 0, 0};
  for (int b = 1; b < 26; b++) put(b, g[Parent(b)], g[b]);
  const int distal[5] = {4, 9, 14, 19, 24};
  for (int k = 0; k < 5; k++) put(26 + k, g[0], Pose{Mul(g[distal[k]].q, axes.aux[k]), g[distal[k]].p});
}

// The controller grip pose OpenXR would give for a hand holding a controller, from the hand's palm joint: +X normal to
// the palm (away from it on the left hand, into it on the right), -Z from the little finger towards the thumb, Y
// towards the wrist. Orientation (x, y, z, w).
inline void PalmToGrip(bool left, const float palm_q[4], float grip_q[4]) {
  using namespace hand_detail;
  // Right: grip axes (palm Y, palm Z, palm X); left: (-palm Y, palm Z, -palm X).
  const Q r = left ? Q{0.5f, 0.5f, -0.5f, -0.5f} : Q{0.5f, 0.5f, 0.5f, 0.5f};
  const Q q = Mul(Q{palm_q[3], palm_q[0], palm_q[1], palm_q[2]}, r);
  grip_q[0] = q.x; grip_q[1] = q.y; grip_q[2] = q.z; grip_q[3] = q.w;
}

// Smooths a hand's joints against tracking tremor (a "One Euro" filter, Casiez et al. 2012): strong smoothing while the
// hand is still, little delay while it moves fast. One cut-off frequency per sample for the whole hand, from the
// fastest of the palm, thumb tip and index tip, so the fingers keep their shape.
struct HandSmoother {
  HandJointPose prev[kTrackedHandJoints];
  float speed = 0;          // m/s, itself smoothed
  int64_t time_ns = 0;
  bool primed = false;

  void Reset() { primed = false; }
  // strength 0..1 (0: off). t_ns: the sample's time.
  void Apply(HandJointPose* j, int64_t t_ns, float strength) {
    using namespace hand_detail;
    const float dt = primed ? float(t_ns - time_ns) / 1e9f : 0;
    time_ns = t_ns;
    if (strength <= 0 || !primed || dt <= 0 || dt > 0.1f) {
      for (int i = 0; i < kTrackedHandJoints; i++) prev[i] = j[i];
      primed = true;
      speed = 0;
      return;
    }
    auto alpha = [dt](float cutoff) { return 1.0f / (1.0f + 1.0f / (2 * 3.14159265f * cutoff * dt)); };
    float raw = 0;
    for (int i : {0, 5, 10}) {
      const V d = Sub(V{j[i].p[0], j[i].p[1], j[i].p[2]}, V{prev[i].p[0], prev[i].p[1], prev[i].p[2]});
      raw = std::fmax(raw, std::sqrt(Dot(d, d)) / dt);
    }
    speed += alpha(1.0f) * (raw - speed);
    // 0 %: 10 Hz at rest; 100 %: 0.4 Hz at rest. Fast moves open it up (4 Hz more per m/s).
    const float min_cutoff = std::pow(10.0f, 1.0f - 1.4f * strength);
    const float a = alpha(min_cutoff + 4.0f * speed);
    for (int i = 0; i < kTrackedHandJoints; i++) {
      HandJointPose& p = prev[i];
      for (int k = 0; k < 3; k++) p.p[k] += a * (j[i].p[k] - p.p[k]);
      float dot = 0;
      for (int k = 0; k < 4; k++) dot += p.q[k] * j[i].q[k];
      const float sign = dot < 0 ? -1.0f : 1.0f;   // the shorter way round
      float n = 0;
      for (int k = 0; k < 4; k++) { p.q[k] += a * (sign * j[i].q[k] - p.q[k]); n += p.q[k] * p.q[k]; }
      n = std::sqrt(n);
      for (int k = 0; k < 4; k++) p.q[k] /= n;
      j[i] = p;
    }
  }
};

// How bent a finger is, 0 (open) to about 1 (fist), from its three flexion bones (first: the proximal bone, 7 index,
// 12 middle, 17 ring, 22 pinky): the turn about each bone's Z axis (the flexion axis) away from the open hand, against
// the fist angles BuildHand uses.
inline float BentAmount(bool left, const vr::VRBoneTransform_t* bones, int first) {
  using namespace hand_detail;
  const vr::VRBoneTransform_t* open = left ? kLeftOpenPose : kRightOpenPose;
  const float fist[3] = {75, 95, 65};
  float sum = 0, full = 0;
  for (int k = 0; k < 3; k++) {
    Q r = Mul(Conj(FromBone(open[first + k].orientation)), FromBone(bones[first + k].orientation));
    if (r.w < 0) r = {-r.w, -r.x, -r.y, -r.z};
    sum += 2 * std::atan2(r.z, r.w) * 180 / 3.14159265f;
    full += fist[k];
  }
  return sum / full;
}

// Ring finger apart from the little finger: bending the little finger alone (to touch the thumb) pulls the ring finger
// along, so gestures read from finger bends (VRChat's) cannot tell them apart. While the little finger is bent well
// beyond the ring finger, the ring finger is opened in proportion; a fist (both bent alike) is left as it is.
inline void SeparateRing(bool left, vr::VRBoneTransform_t* bones) {
  using namespace hand_detail;
  const float ring = BentAmount(left, bones, 17), pinky = BentAmount(left, bones, 22);
  const float d = pinky - ring;
  if (d <= 0.1f) return;
  const float keep = std::fmax(0.0f, 1.0f - 2.0f * (d - 0.1f));   // 0.6 apart: the ring finger fully open
  const vr::VRBoneTransform_t* open = left ? kLeftOpenPose : kRightOpenPose;
  for (int b = 17; b <= 19; b++) {
    const Q o = FromBone(open[b].orientation);
    Q c = FromBone(bones[b].orientation);
    if (o.w * c.w + o.x * c.x + o.y * c.y + o.z * c.z < 0) c = {-c.w, -c.x, -c.y, -c.z};
    Q q = {o.w + keep * (c.w - o.w), o.x + keep * (c.x - o.x), o.y + keep * (c.y - o.y), o.z + keep * (c.z - o.z)};
    const float n = std::sqrt(q.w * q.w + q.x * q.x + q.y * q.y + q.z * q.z);
    bones[b].orientation = {q.w / n, q.x / n, q.y / n, q.z / n};
  }
}

// Pinch (thumb and index tips together) and fist (the other three fingertips near the palm), 0..1, for the trigger and
// grip of a hand used as a controller.
inline void HandGestures(const HandJointPose* j, float* pinch, float* fist) {
  using namespace hand_detail;
  auto pos = [&](int i) { return V{j[i].p[0], j[i].p[1], j[i].p[2]}; };
  auto ramp = [](float d, float full, float none) {
    const float t = (none - d) / (none - full);
    return t < 0 ? 0.0f : t > 1 ? 1.0f : t;
  };
  const V d = Sub(pos(5), pos(10));
  *pinch = ramp(std::sqrt(Dot(d, d)), 0.015f, 0.04f);
  float sum = 0;
  for (int tip : {15, 20, 25}) {
    const V e = Sub(pos(tip), pos(0));
    sum += ramp(std::sqrt(Dot(e, e)), 0.045f, 0.08f);
  }
  *fist = sum / 3;
}

}  // namespace newlink
