// See body_face.h.
// SPDX-License-Identifier: GPL-3.0-or-later
#include "body_face.h"

#include <android/log.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <ctime>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "NewLink", __VA_ARGS__)

namespace {

// PICO's face tracking, as its runtime exposes it (community documentation of the PICO 4 internals). Tracking modes
// are bits; the face data comes as one block.
constexpr const char* kPicoEyeTrackingExtension = "XR_PICO_eye_tracking";
constexpr uint32_t kModeRotation = 0x1, kModePosition = 0x2, kModeEye = 0x4, kModeFace = 0x8;
constexpr int32_t kGetFace = 3;
struct PicoFaceData {               // 896 bytes, PICO's face packet layout
  int64_t time;
  float weights[nlp::kFaceWeights];
  float video_input_valid[10];
  float laughing;
  float emotion[10];
  float reserved[128];
};
static_assert(sizeof(PicoFaceData) == 896, "PICO face data size");

void PutPose(float* out, const XrPosef& p) {
  out[0] = p.orientation.x; out[1] = p.orientation.y; out[2] = p.orientation.z; out[3] = p.orientation.w;
  out[4] = p.position.x; out[5] = p.position.y; out[6] = p.position.z;
}

}  // namespace

void BodyFace::PickExtensions(const std::vector<XrExtensionProperties>& exts, std::vector<const char*>* enable) {
  bool eye_gaze = false;
  for (auto& e : exts) {
    if (!std::strcmp(e.extensionName, XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME)) eye_gaze = true;
    if (!std::strcmp(e.extensionName, XR_BD_BODY_TRACKING_EXTENSION_NAME)) {
      enable->push_back(XR_BD_BODY_TRACKING_EXTENSION_NAME);
      has_body_ = true;          // confirmed in Init, from the system's properties
    }
    // PICO's own body tracking extensions: they carry the Motion Trackers' connection state (as in PICO Connect).
    if (!std::strcmp(e.extensionName, "XR_PICO_body_tracking")) enable->push_back("XR_PICO_body_tracking");
    if (!std::strcmp(e.extensionName, "XR_BD_motion_tracking")) enable->push_back("XR_BD_motion_tracking");
    if (!std::strcmp(e.extensionName, XR_EXT_HAND_TRACKING_EXTENSION_NAME)) {
      enable->push_back(XR_EXT_HAND_TRACKING_EXTENSION_NAME);
      has_hands_ = true;         // confirmed in Init, from the system's properties
    }
    // Meta's face and per-eye tracking (Quest Pro). The face's eye-look weights need the eye extension enabled too.
    if (!std::strcmp(e.extensionName, XR_FB_FACE_TRACKING2_EXTENSION_NAME)) {
      enable->push_back(XR_FB_FACE_TRACKING2_EXTENSION_NAME);
      has_face_fb_ = true;       // confirmed in Init, from the system's properties
    }
    if (!std::strcmp(e.extensionName, XR_FB_EYE_TRACKING_SOCIAL_EXTENSION_NAME)) {
      enable->push_back(XR_FB_EYE_TRACKING_SOCIAL_EXTENSION_NAME);
      has_eyes_fb_ = true;       // confirmed in Init, from the system's properties
    }
    if (!std::strcmp(e.extensionName, kPicoEyeTrackingExtension)) {
      enable->push_back(kPicoEyeTrackingExtension);
      has_face_ = true;          // confirmed in Init, once its functions are found
    }
  }
  // PICO's runtime hands out its face functions only with the eye gaze extension enabled too.
  if (has_face_ && eye_gaze) enable->push_back(XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME);
}

PFN_xrVoidFunction BodyFace::Find(const char* name) {
  PFN_xrVoidFunction f = nullptr;
  if (XR_SUCCEEDED(xrGetInstanceProcAddr(instance_, name, &f)) && f) return f;
  f = nullptr;
  if (runtime_gpa_ && XR_SUCCEEDED(runtime_gpa_(instance_, name, &f)) && f) return f;
  return nullptr;
}

// The HMD system's properties, with `chain` (extension property structures) filled in.
bool BodyFace::SystemProperties(void* chain) {
  XrSystemGetInfo gi{XR_TYPE_SYSTEM_GET_INFO};
  gi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
  XrSystemId sys = XR_NULL_SYSTEM_ID;
  XrSystemProperties sp{XR_TYPE_SYSTEM_PROPERTIES, chain};
  return XR_SUCCEEDED(xrGetSystem(instance_, &gi, &sys)) && XR_SUCCEEDED(xrGetSystemProperties(instance_, sys, &sp));
}

void BodyFace::Init(XrInstance instance, XrSession session, PFN_xrGetInstanceProcAddr runtime_gpa) {
  instance_ = instance;
  session_ = session;
  runtime_gpa_ = runtime_gpa;
  if (has_body_) {
    XrSystemGetInfo gi{XR_TYPE_SYSTEM_GET_INFO};
    gi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XrSystemId sys = XR_NULL_SYSTEM_ID;
    XrSystemBodyTrackingPropertiesBD bp{XR_TYPE_SYSTEM_BODY_TRACKING_PROPERTIES_BD};
    XrSystemProperties sp{XR_TYPE_SYSTEM_PROPERTIES, &bp};
    if (XR_SUCCEEDED(xrGetSystem(instance_, &gi, &sys))) xrGetSystemProperties(instance_, sys, &sp);
    create_body_ = reinterpret_cast<PFN_xrCreateBodyTrackerBD>(Find("xrCreateBodyTrackerBD"));
    destroy_body_ = reinterpret_cast<PFN_xrDestroyBodyTrackerBD>(Find("xrDestroyBodyTrackerBD"));
    locate_body_ = reinterpret_cast<PFN_xrLocateBodyJointsBD>(Find("xrLocateBodyJointsBD"));
    has_body_ = bp.supportsBodyTracking && create_body_ && destroy_body_ && locate_body_;
    get_body_state_ = reinterpret_cast<GetBodyState>(Find("xrGetBodyTrackingStateBD"));
    get_connect_ = reinterpret_cast<GetTrackerConnect>(Find("xrGetBodyTrackerConnectStatePICO"));
    LOGI("tracking: tracker state %s, tracker connection %s", get_body_state_ ? "found" : "missing",
         get_connect_ ? "found" : "missing");
  }
  if (has_hands_) {
    XrSystemGetInfo gi{XR_TYPE_SYSTEM_GET_INFO};
    gi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XrSystemId sys = XR_NULL_SYSTEM_ID;
    XrSystemHandTrackingPropertiesEXT hp{XR_TYPE_SYSTEM_HAND_TRACKING_PROPERTIES_EXT};
    XrSystemProperties sp{XR_TYPE_SYSTEM_PROPERTIES, &hp};
    if (XR_SUCCEEDED(xrGetSystem(instance_, &gi, &sys))) xrGetSystemProperties(instance_, sys, &sp);
    create_hand_ = reinterpret_cast<PFN_xrCreateHandTrackerEXT>(Find("xrCreateHandTrackerEXT"));
    destroy_hand_ = reinterpret_cast<PFN_xrDestroyHandTrackerEXT>(Find("xrDestroyHandTrackerEXT"));
    locate_hand_ = reinterpret_cast<PFN_xrLocateHandJointsEXT>(Find("xrLocateHandJointsEXT"));
    has_hands_ = hp.supportsHandTracking && create_hand_ && destroy_hand_ && locate_hand_;
  }
  if (has_face_) {
    set_mode_ = reinterpret_cast<SetTrackingMode>(Find("xrSetTrackingModePICO"));
    get_face_ = reinterpret_cast<GetFaceData>(Find("xrGetFaceTrackingDataPICO"));
    if (!set_mode_ || !get_face_)
      LOGI("tracking: PICO face functions missing (tracking mode %s, face data %s)", set_mode_ ? "found" : "missing",
           get_face_ ? "found" : "missing");
    has_face_ = set_mode_ && get_face_;
  }
  if (has_face_fb_) {
    XrSystemFaceTrackingProperties2FB fp{XR_TYPE_SYSTEM_FACE_TRACKING_PROPERTIES2_FB};
    SystemProperties(&fp);
    create_face_fb_ = reinterpret_cast<PFN_xrCreateFaceTracker2FB>(Find("xrCreateFaceTracker2FB"));
    destroy_face_fb_ = reinterpret_cast<PFN_xrDestroyFaceTracker2FB>(Find("xrDestroyFaceTracker2FB"));
    get_weights_fb_ = reinterpret_cast<PFN_xrGetFaceExpressionWeights2FB>(Find("xrGetFaceExpressionWeights2FB"));
    face_fb_audio_ = !fp.supportsVisualFaceTracking && fp.supportsAudioFaceTracking;
    has_face_fb_ = (fp.supportsVisualFaceTracking || fp.supportsAudioFaceTracking) && create_face_fb_ &&
                   destroy_face_fb_ && get_weights_fb_;
    LOGI("tracking: Meta face tracking: cameras %d, audio %d", int(fp.supportsVisualFaceTracking),
         int(fp.supportsAudioFaceTracking));
  }
  if (has_eyes_fb_) {
    XrSystemEyeTrackingPropertiesFB ep{XR_TYPE_SYSTEM_EYE_TRACKING_PROPERTIES_FB};
    SystemProperties(&ep);
    create_eyes_fb_ = reinterpret_cast<PFN_xrCreateEyeTrackerFB>(Find("xrCreateEyeTrackerFB"));
    destroy_eyes_fb_ = reinterpret_cast<PFN_xrDestroyEyeTrackerFB>(Find("xrDestroyEyeTrackerFB"));
    get_gazes_fb_ = reinterpret_cast<PFN_xrGetEyeGazesFB>(Find("xrGetEyeGazesFB"));
    has_eyes_fb_ = ep.supportsEyeTracking && create_eyes_fb_ && destroy_eyes_fb_ && get_gazes_fb_;
  }
  LOGI("tracking: body %s, face %s, hands %s, eyes %s", has_body_ ? "available" : "not available",
       has_face_ ? "available (PICO)" : has_face_fb_ ? (face_fb_audio_ ? "available (Meta, audio only)" : "available (Meta)")
                                       : "not available",
       has_hands_ ? "available" : "not available", has_eyes_fb_ ? "available (Meta)" : "not separate");
}

// The trackers' state, logged when it changes. The connection state's layout is not documented: it is read into a
// zeroed buffer much larger than it. Its first word is 0 with every Motion Tracker off and non-zero with any on (seen
// on a PICO 4 Pro: 00 00 00 00 off, 01 02 00 00 on).
void BodyFace::CheckTrackers() {
  int32_t status = -1, error = -1;
  XrResult rs = XR_ERROR_FUNCTION_UNSUPPORTED, rc = XR_ERROR_FUNCTION_UNSUPPORTED;
  if (get_body_state_) rs = get_body_state_(instance_, &status, &error);
  alignas(8) uint8_t buf[1024] = {};
  if (get_connect_) rc = get_connect_(instance_, buf);
  int32_t count = -1;
  if (XR_SUCCEEDED(rc)) std::memcpy(&count, buf, sizeof count);
  if (XR_SUCCEEDED(rc)) trackers_on_ = count > 0;
  char head[200];
  int n = std::snprintf(head, sizeof head, "state %d (%d, error %d), connection %d:", int(rs), status, error, int(rc));
  for (int i = 0; i < 48 && n < int(sizeof head) - 4; i++) n += std::snprintf(head + n, sizeof head - n, "%s%02x", i % 4 ? "" : " ", buf[i]);
  if (state_logged_ != head) {
    state_logged_ = head;
    LOGI("tracking: trackers %s; %s", trackers_on_ ? "on" : "off", head);
  }
}

void BodyFace::Configure(uint32_t flags) {
  if (!face_available()) flags &= ~(nlp::kTrackFace | nlp::kTrackEyes);
  if (!has_body_) flags &= ~nlp::kTrackBody;
  if (!has_hands_) flags &= ~nlp::kTrackHands;
  if (!(flags & nlp::kTrackFace)) flags &= ~nlp::kTrackEyes;
  // The foveated encoder's gaze (kTrackGaze) is read from PICO's face data (ReadEyeLook): eye and face modes on.
  auto mode_of = [&](uint32_t f) {
    uint32_t m = kModeRotation | kModePosition;
    if (f & nlp::kTrackFace) m |= kModeFace;
    if ((f & nlp::kTrackEyes) || (has_face_ && (f & nlp::kTrackGaze))) m |= kModeEye;
    if (has_face_ && (f & nlp::kTrackGaze)) m |= kModeFace;   // the eye-look weights come with the face data
    return m;
  };
  const uint32_t face_want = flags & (nlp::kTrackFace | nlp::kTrackEyes);
  const uint32_t mode = mode_of(flags);
  if (has_face_ && set_mode_ && mode != mode_of(flags_)) {
    const XrResult r = set_mode_(session_, mode);
    LOGI("tracking: face %s, eyes %s (tracking mode 0x%x: %d)", face_want ? "on" : "off", (mode & kModeEye) ? "on" : "off",
         mode, int(r));
    face_mode_ = mode;
    face_mode_ok_ = XR_SUCCEEDED(r);
    face_retry_ = 0;
    last_face_time_ = 0;
    face_errors_ = 0;
  }
  if (has_face_fb_ || has_eyes_fb_) {
    // Meta: the face tracker while the face is wanted; the eye tracker for the eyes (the face's eye weights, and the
    // direction of each eye) and for the foveated encoder's gaze.
    fb_retry_ = 0;
    StartFb((flags & nlp::kTrackFace) != 0, (flags & (nlp::kTrackEyes | nlp::kTrackGaze)) != 0);
  }
  if ((flags & nlp::kTrackBody) && body_ == XR_NULL_HANDLE) {
    XrBodyTrackerCreateInfoBD ci{XR_TYPE_BODY_TRACKER_CREATE_INFO_BD};
    ci.jointSet = XR_BODY_JOINT_SET_FULL_BODY_JOINTS_BD;
    const XrResult r = create_body_(session_, &ci, &body_);
    if (XR_FAILED(r)) body_ = XR_NULL_HANDLE;
    LOGI("tracking: body tracker %s (%d)", body_ ? "on" : "could not start", int(r));
    body_logged_ = false;
  } else if (!(flags & nlp::kTrackBody) && body_ != XR_NULL_HANDLE) {
    destroy_body_(body_);
    body_ = XR_NULL_HANDLE;
    LOGI("tracking: body tracker off");
  }
  if ((flags & nlp::kTrackHands) && hand_[0] == XR_NULL_HANDLE) {
    for (int h = 0; h < 2; h++) {
      XrHandTrackerCreateInfoEXT ci{XR_TYPE_HAND_TRACKER_CREATE_INFO_EXT};
      ci.hand = h == 0 ? XR_HAND_LEFT_EXT : XR_HAND_RIGHT_EXT;
      ci.handJointSet = XR_HAND_JOINT_SET_DEFAULT_EXT;
      const XrResult r = create_hand_(session_, &ci, &hand_[h]);
      if (XR_FAILED(r)) hand_[h] = XR_NULL_HANDLE;
      LOGI("tracking: %s hand tracker %s (%d)", h == 0 ? "left" : "right", hand_[h] ? "on" : "could not start", int(r));
    }
    hands_state_ = 99;
  } else if (!(flags & nlp::kTrackHands) && hand_[0] != XR_NULL_HANDLE) {
    for (auto& h : hand_)
      if (h != XR_NULL_HANDLE) { destroy_hand_(h); h = XR_NULL_HANDLE; }
    LOGI("tracking: hand trackers off");
  }
  flags_ = flags;
}

bool BodyFace::ReadHands(XrSpace base, XrTime time, nlp::Hands* out) {
  if (hand_[0] == XR_NULL_HANDLE && hand_[1] == XR_NULL_HANDLE) return false;
  *out = nlp::Hands{};
  out->time = time;
  out->joint_count = nlp::kHandJoints;
  static_assert(nlp::kHandJoints == XR_HAND_JOINT_COUNT_EXT, "hand joint count");
  uint32_t state = 0;
  for (int h = 0; h < 2; h++) {
    if (hand_[h] == XR_NULL_HANDLE) continue;
    XrHandJointLocationEXT joints[XR_HAND_JOINT_COUNT_EXT] = {};
    XrHandJointLocationsEXT locs{XR_TYPE_HAND_JOINT_LOCATIONS_EXT};
    locs.jointCount = XR_HAND_JOINT_COUNT_EXT;
    locs.jointLocations = joints;
    XrHandJointsLocateInfoEXT li{XR_TYPE_HAND_JOINTS_LOCATE_INFO_EXT};
    li.baseSpace = base;
    li.time = time;
    if (XR_FAILED(locate_hand_(hand_[h], &li, &locs)) || !locs.isActive) continue;
    out->flags[h] = 1;
    state |= 1u << h;
    for (uint32_t j = 0; j < nlp::kHandJoints; j++) {
      out->joints[h][j].flags = uint32_t(joints[j].locationFlags & 0xF);
      PutPose(out->joints[h][j].pose, joints[j].pose);
      out->joints[h][j].radius = joints[j].radius;
    }
  }
  if (state != hands_state_) {
    hands_state_ = state;
    LOGI("tracking: hands now left %s, right %s", (state & 1) ? "tracked" : "not tracked",
         (state & 2) ? "tracked" : "not tracked");
  }
  return true;
}

// Starts or stops Meta's trackers to match `face` and `eyes`. A tracker that cannot start yet (permission not granted)
// stays null and is tried again by the reads.
void BodyFace::StartFb(bool face, bool eyes) {
  face = face && has_face_fb_;
  eyes = eyes && has_eyes_fb_;
  if (face && face_fb_ == XR_NULL_HANDLE) {
    XrFaceTrackingDataSource2FB sources[2] = {XR_FACE_TRACKING_DATA_SOURCE2_VISUAL_FB, XR_FACE_TRACKING_DATA_SOURCE2_AUDIO_FB};
    XrFaceTrackerCreateInfo2FB ci{XR_TYPE_FACE_TRACKER_CREATE_INFO2_FB};
    ci.faceExpressionSet = XR_FACE_EXPRESSION_SET2_DEFAULT_FB;
    // Cameras first; the microphone too where the runtime allows it (it takes over when the cameras cannot see).
    ci.requestedDataSourceCount = face_fb_audio_ ? 1 : 2;
    ci.requestedDataSources = face_fb_audio_ ? &sources[1] : sources;
    XrResult r = create_face_fb_(session_, &ci, &face_fb_);
    if (XR_FAILED(r) && !face_fb_audio_) {   // the microphone refused (no RECORD_AUDIO): cameras only
      face_fb_ = XR_NULL_HANDLE;
      ci.requestedDataSourceCount = 1;
      r = create_face_fb_(session_, &ci, &face_fb_);
    }
    if (XR_FAILED(r)) face_fb_ = XR_NULL_HANDLE;
    if (fb_retry_ == 0 || face_fb_) LOGI("tracking: Meta face tracker %s (%d)", face_fb_ ? "on" : "could not start (permission?)", int(r));
    fb_last_time_ = 0;
  } else if (!face && face_fb_ != XR_NULL_HANDLE) {
    destroy_face_fb_(face_fb_);
    face_fb_ = XR_NULL_HANDLE;
    LOGI("tracking: Meta face tracker off");
  }
  if (eyes && eyes_fb_ == XR_NULL_HANDLE) {
    XrEyeTrackerCreateInfoFB ci{XR_TYPE_EYE_TRACKER_CREATE_INFO_FB};
    const XrResult r = create_eyes_fb_(session_, &ci, &eyes_fb_);
    if (XR_FAILED(r)) eyes_fb_ = XR_NULL_HANDLE;
    if (fb_retry_ == 0 || eyes_fb_) LOGI("tracking: Meta eye tracker %s (%d)", eyes_fb_ ? "on" : "could not start (permission?)", int(r));
    fb_eye_state_ = -1;
  } else if (!eyes && eyes_fb_ != XR_NULL_HANDLE) {
    destroy_eyes_fb_(eyes_fb_);
    eyes_fb_ = XR_NULL_HANDLE;
    LOGI("tracking: Meta eye tracker off");
  }
}

// Both eyes' directions in `view`: true when the call worked; valid[i] says which eyes are tracked.
bool BodyFace::ReadEyesFb(XrSpace view, XrTime time, float dir[2][3], bool valid[2]) {
  valid[0] = valid[1] = false;
  if (eyes_fb_ == XR_NULL_HANDLE) return false;
  XrEyeGazesInfoFB gi{XR_TYPE_EYE_GAZES_INFO_FB};
  gi.baseSpace = view;
  gi.time = time;
  XrEyeGazesFB eg{XR_TYPE_EYE_GAZES_FB};
  if (XR_FAILED(get_gazes_fb_(eyes_fb_, &gi, &eg))) return false;
  for (int i = 0; i < 2; i++) {
    valid[i] = eg.gaze[i].isValid;
    // Each eye looks along its pose's -z.
    const XrQuaternionf& q = eg.gaze[i].gazePose.orientation;
    dir[i][0] = -2 * (q.x * q.z + q.w * q.y);
    dir[i][1] = -2 * (q.y * q.z - q.w * q.x);
    dir[i][2] = -(1 - 2 * (q.x * q.x + q.y * q.y));
  }
  const int state = (valid[0] ? 1 : 0) | (valid[1] ? 2 : 0);
  if (state != fb_eye_state_) {
    fb_eye_state_ = state;
    LOGI("tracking: Meta eyes now left %s, right %s", valid[0] ? "tracked" : "not tracked", valid[1] ? "tracked" : "not tracked");
  }
  return true;
}

bool BodyFace::ReadEyeGaze(XrSpace view, XrTime time, float out[3]) {
  if (!has_eyes_fb_ || !(flags_ & nlp::kTrackGaze)) return false;
  if (eyes_fb_ == XR_NULL_HANDLE) {
    if (++fb_retry_ % 300) return false;   // permission not granted yet: tried again every few seconds
    StartFb(face_fb_ != XR_NULL_HANDLE, true);
    if (eyes_fb_ == XR_NULL_HANDLE) return false;
  }
  float d[2][3];
  bool valid[2];
  if (!ReadEyesFb(view, time, d, valid) || !(valid[0] || valid[1])) return false;
  float s[3] = {0, 0, 0};
  for (int i = 0; i < 2; i++)
    if (valid[i]) for (int k = 0; k < 3; k++) s[k] += d[i][k];
  const float n = std::sqrt(s[0] * s[0] + s[1] * s[1] + s[2] * s[2]);
  if (n < 1e-4f) return false;
  for (int k = 0; k < 3; k++) out[k] = s[k] / n;
  return true;
}

// Meta's weights, sent in their own order (nlp::kFaceFb): NewLink's VRCFaceTracking module maps them.
bool BodyFace::ReadFaceFb(XrSpace view, XrTime time, nlp::Face* f) {
  const bool want_eyes = has_eyes_fb_ && (flags_ & (nlp::kTrackEyes | nlp::kTrackGaze));
  if (face_fb_ == XR_NULL_HANDLE || (want_eyes && eyes_fb_ == XR_NULL_HANDLE)) {
    // A tracker refused (permission not granted yet): tried again every few seconds.
    if (++fb_retry_ % 300 == 0) StartFb(true, want_eyes);
    if (face_fb_ == XR_NULL_HANDLE) return false;
  }
  float w[XR_FACE_EXPRESSION2_COUNT_FB] = {};
  float conf[XR_FACE_CONFIDENCE2_COUNT_FB] = {};
  XrFaceExpressionInfo2FB info{XR_TYPE_FACE_EXPRESSION_INFO2_FB};
  info.time = time;
  XrFaceExpressionWeights2FB ew{XR_TYPE_FACE_EXPRESSION_WEIGHTS2_FB};
  ew.weightCount = XR_FACE_EXPRESSION2_COUNT_FB;
  ew.weights = w;
  ew.confidenceCount = XR_FACE_CONFIDENCE2_COUNT_FB;
  ew.confidences = conf;
  face_calls_++;
  const XrResult r = get_weights_fb_(face_fb_, &info, &ew);
  if (XR_FAILED(r)) {
    if (++face_errors_ == 1 || face_errors_ % 1000 == 0) LOGI("tracking: Meta face weights unavailable (%d)", int(r));
    return false;
  }
  if (!ew.isValid || ew.time == fb_last_time_) { ReportFace(nullptr); return false; }
  static_assert(XR_FACE_EXPRESSION2_COUNT_FB == nlp::kFaceWeightsFb, "Meta face weight count");
  if (!fb_last_time_) LOGI("tracking: Meta face data flowing (source %s, eye weights %s)",
                           ew.dataSource == XR_FACE_TRACKING_DATA_SOURCE2_VISUAL_FB ? "cameras" : "audio",
                           ew.isEyeFollowingBlendshapesValid ? "follow the eyes" : "do not follow the eyes");
  fb_last_time_ = ew.time;
  face_new_++;
  *f = nlp::Face{};
  f->time = ew.time;
  f->source = nlp::kFaceFb;
  f->flags = nlp::kFaceFlagValid | (ew.isEyeFollowingBlendshapesValid ? nlp::kFaceFlagEyeWeights : 0u);
  std::memcpy(f->weights, w, sizeof w);
  ReportFace(f->weights);
  bool valid[2];
  if ((flags_ & nlp::kTrackEyes) && ReadEyesFb(view, time, f->eye_dir, valid) && valid[0] && valid[1])
    f->flags |= nlp::kFaceFlagEyeDir;
  return true;
}

bool BodyFace::ReadFace(XrSpace view, XrTime time, nlp::Face* f) {
  if (!(flags_ & nlp::kTrackFace)) return false;
  if (has_face_fb_) return ReadFaceFb(view, time, f);
  if (!has_face_) return false;
  return ReadFacePico(f);
}

bool BodyFace::ReadFacePico(nlp::Face* f) {
  // The tracking mode was refused (permission not granted yet, eye tracking service busy): asked again every few
  // seconds, so that the face starts once the user allows it.
  if (!face_mode_ok_) {
    if (++face_retry_ % 300) return false;
    face_mode_ok_ = XR_SUCCEEDED(set_mode_(session_, face_mode_));
    if (face_mode_ok_) { LOGI("tracking: face tracking mode accepted"); face_errors_ = 0; }
    else return false;
  }
  if (face_errors_ > 100) return false;
  face_calls_++;
  PicoFaceData d{};
  const XrResult r = get_face_(session_, 0, kGetFace, &d);
  if (XR_FAILED(r)) {
    if (++face_errors_ == 1 || face_errors_ == 100)
      LOGI("tracking: face data unavailable (%d; face and eye tracking permissions granted?)", int(r));
    return false;
  }
  if (d.time == 0 || d.time == last_face_time_) { ReportFace(nullptr); return false; }
  face_new_++;
  ReportFace(d.weights);
  if (!last_face_time_) LOGI("tracking: face data flowing");
  last_face_time_ = d.time;
  *f = nlp::Face{};
  f->time = d.time;
  f->source = nlp::kFacePico;
  f->flags = 1;
  std::memcpy(f->weights, d.weights, sizeof f->weights);
  f->laughing = d.laughing;
  return true;
}

bool BodyFace::ReadEyeLook(float* x, float* y) {
  if (!has_face_ || !get_face_ || !(flags_ & nlp::kTrackGaze)) return false;
  if (!face_mode_ok_) {
    if (flags_ & nlp::kTrackFace) return false;   // ReadFace asks again for the mode
    if (++face_retry_ % 300) return false;
    face_mode_ok_ = XR_SUCCEEDED(set_mode_(session_, face_mode_));
    if (!face_mode_ok_) return false;
    LOGI("tracking: eye tracking mode accepted");
  }
  PicoFaceData d{};
  if (XR_FAILED(get_face_(session_, 0, kGetFace, &d)) || d.time == 0) return false;
  // Weights (vrcft/NewLinkModule.cs, P): EyeLookDown_L 0, EyeLookIn_L 2, EyeLookIn_R 11, EyeLookDown_R 12,
  // EyeLookUp_L 31, EyeLookUp_R 35, EyeLookOut_L 44, EyeLookOut_R 45. Looking right is in for the left eye, out for the
  // right one.
  const float* w = d.weights;
  *x = 0.5f * ((w[2] - w[44]) + (w[45] - w[11]));
  *y = 0.5f * ((w[31] - w[0]) + (w[35] - w[12]));
  // Every 10 s: how often PICO gives a new sample, and the range the weights covered (to tune the gaze's reach).
  if (d.time != look_last_time_) {
    look_last_time_ = d.time;
    look_new_++;
  }
  look_min_x_ = std::min(look_min_x_, *x); look_max_x_ = std::max(look_max_x_, *x);
  look_min_y_ = std::min(look_min_y_, *y); look_max_y_ = std::max(look_max_y_, *y);
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  const int64_t now = int64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
  if (!look_report_ns_) look_report_ns_ = now;
  if (now - look_report_ns_ >= 10000000000LL) {
    LOGI("eye look: %.1f new samples/s, x %.2f..%.2f, y %.2f..%.2f", look_new_ * 1e9 / double(now - look_report_ns_),
         look_min_x_, look_max_x_, look_min_y_, look_max_y_);
    look_report_ns_ = now;
    look_new_ = 0;
    look_min_x_ = look_min_y_ = 1;
    look_max_x_ = look_max_y_ = -1;
  }
  return true;
}

void BodyFace::ReportFace(const float* w) {
  if (w)
    for (uint32_t i = 0; i < nlp::kFaceWeights; i++) face_max_ = w[i] > face_max_ ? w[i] : face_max_;
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  const int64_t now = int64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
  if (!face_report_ns_) face_report_ns_ = now;
  if (now - face_report_ns_ < 10000000000LL) return;
  // Weights 7, 28, 38: jaw open, left and right eye blink (vrcft/NewLinkModule.cs, P).
  LOGI("tracking: face %d calls, %d new samples in 10 s, largest weight %.2f%s", face_calls_, face_new_, face_max_,
       w ? "" : " (no new sample at the last call)");
  // Meta: JAW_DROP 24, EYES_CLOSED_L 12, EYES_CLOSED_R 13.
  if (w && has_face_fb_) LOGI("tracking: face jaw open %.2f, eyes closed %.2f %.2f", w[24], w[12], w[13]);
  else if (w) LOGI("tracking: face jaw open %.2f, blink %.2f %.2f", w[7], w[28], w[38]);
  face_calls_ = face_new_ = 0;
  face_max_ = 0;
  face_report_ns_ = now;
}

bool BodyFace::ReadBody(XrSpace base, XrTime time, nlp::Body* b) {
  if (body_ == XR_NULL_HANDLE) return false;
  XrBodyJointLocationBD joints[XR_BODY_JOINT_COUNT_BD] = {};
  XrBodyJointLocationsBD locs{XR_TYPE_BODY_JOINT_LOCATIONS_BD};
  locs.jointLocationCount = XR_BODY_JOINT_COUNT_BD;
  locs.jointLocations = joints;
  XrBodyJointsLocateInfoBD li{XR_TYPE_BODY_JOINTS_LOCATE_INFO_BD};
  li.baseSpace = base;
  li.time = time;
  const XrResult r = locate_body_(body_, &li, &locs);
  if (!body_logged_) {
    LOGI("tracking: body joints %d, all tracked %d", int(r), int(locs.allJointPosesTracked));
    body_logged_ = XR_SUCCEEDED(r);
  }
  *b = nlp::Body{};
  b->time = time;
  b->joint_count = nlp::kBodyJoints;
  if (++state_frame_ >= 45) { state_frame_ = 0; CheckTrackers(); }   // about twice a second
  if (XR_FAILED(r)) {   // sent as not valid: the PC holds its trackers still
    if (body_state_ != -2) { body_state_ = -2; LOGI("tracking: body joints unavailable (%d)", int(r)); }
    return true;
  }
  bool any = false;
  int valid = 0, tracked = 0;
  for (uint32_t j = 0; j < nlp::kBodyJoints; j++) {
    b->joints[j].flags = uint32_t(joints[j].locationFlags & 0xF);
    PutPose(b->joints[j].pose, joints[j].pose);
    any |= (joints[j].locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) != 0;
    valid += (joints[j].locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) != 0;
    tracked += (joints[j].locationFlags & XR_SPACE_LOCATION_POSITION_TRACKED_BIT) != 0;
  }
  if (!trackers_on_) any = false;   // the skeleton PICO keeps estimating without its trackers: not sent as valid
  b->flags = (any ? 1u : 0u) | (locs.allJointPosesTracked ? 2u : 0u);
  // Logged when it changes, to see what the runtime reports as the Motion Trackers are switched off and on.
  const int state = valid * 1000 + tracked * 10 + (locs.allJointPosesTracked ? 1 : 0);
  if (state != body_state_) {
    body_state_ = state;
    LOGI("tracking: body now %d joints valid, %d tracked, all tracked %d", valid, tracked,
         int(locs.allJointPosesTracked));
  }
  return true;
}

void BodyFace::Shutdown() {
  for (auto& h : hand_)
    if (h != XR_NULL_HANDLE && destroy_hand_) { destroy_hand_(h); h = XR_NULL_HANDLE; }
  if (body_ != XR_NULL_HANDLE && destroy_body_) destroy_body_(body_);
  body_ = XR_NULL_HANDLE;
  if (has_face_ && (flags_ & nlp::kTrackFace) && set_mode_) set_mode_(session_, kModeRotation | kModePosition);
  if (face_fb_ != XR_NULL_HANDLE && destroy_face_fb_) destroy_face_fb_(face_fb_);
  face_fb_ = XR_NULL_HANDLE;
  if (eyes_fb_ != XR_NULL_HANDLE && destroy_eyes_fb_) destroy_eyes_fb_(eyes_fb_);
  eyes_fb_ = XR_NULL_HANDLE;
  flags_ = 0;
}
