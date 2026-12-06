// NewLink protocol between the PC (driver_newlink) and the NewLink headset app. Shared by both sides.
//
// Version 2: the headset announces itself on UDP, the PC connects over TCP, and every message is
//   [u8 type][u32 payload length, little endian][payload]
// The first three messages prove that the PC and the headset are paired (nl_auth.h): kAuthPc, kAuthHeadset,
// kAuthConfirm. Either side closes the connection when the other is not paired; nothing else is sent before.
// All numbers are little endian (x86-64 and arm64 both are), structures are packed.
// Poses are 7 floats: quaternion x y z w, then position x y z (metres, OpenXR stage space: y up, -z forward).
// Times are the headset's OpenXR XrTime (nanoseconds).
#pragma once
#include <cmath>
#include <cstdint>

namespace nlp {

constexpr uint32_t kMagic = 0x4B4E4C4E;  // "NLNK"
constexpr uint16_t kVersion = 2;
// NewLink's ports: 9945 and 9946 for the control channel (nl_control.h), then the stream's own. The stream used 9943
// and 9944 before, which are ALVR's: with both installed, each saw the other's traffic. The PC still tries
// kLegacyTcpPort when the headset does not answer on kTcpPort (headset apps from before the change).
constexpr uint16_t kTcpPort = 9947;
constexpr uint16_t kDiscoveryPort = 9948;
constexpr uint16_t kLegacyTcpPort = 9943;
constexpr uint32_t kMaxPayload = 8u << 20;

enum Type : uint8_t {
  kHeadsetInfo = 1,  // headset -> PC, after connecting and whenever FOV, IPD or refresh rate change
  kStreamConfig = 2, // PC -> headset, before the first video frame and whenever the stream changes
  kVideo = 3,        // PC -> headset: VideoHeader + one access unit (Annex-B) for one eye
  kTracking = 4,     // headset -> PC, once per headset frame
  kHaptics = 5,      // PC -> headset
  kPing = 6,         // PC -> headset, answered with kPong
  kPong = 7,
  kStats = 8,        // headset -> PC, once per second
  kKeyFrameRequest = 9,  // headset -> PC, no payload: a frame was lost, the next frame of both eyes must be a key frame
  kAudio = 10,       // PC -> headset: AudioHeader + PCM, PC sound played by the headset
  kMicrophone = 11,  // headset -> PC: AudioHeader + PCM, headset microphone (only while StreamConfig asks for it)
  // Desktop mode (StreamConfig.mode == kModeDesktop): the PC's screen on a virtual screen, used with a controller ray.
  kPointer = 12,     // headset -> PC: Pointer, whenever the ray, the buttons or the wheel change
  kDesktopCommand = 13,  // headset -> PC: DesktopCommand
  kDesktopInfo = 14, // PC -> headset: DesktopInfo, after StreamConfig and whenever the screen changes
  // Face and body tracking (only while StreamConfig.tracking asks for them).
  kFace = 15,        // headset -> PC: Face, whenever the headset has new face data
  kBody = 16,        // headset -> PC: Body, once per headset frame
  kTrackingRequest = 17,  // PC -> headset: uint32 TrackingFlags, replaces StreamConfig.tracking while streaming
  kHands = 18,       // headset -> PC: Hands, once per headset frame while StreamConfig.tracking has kTrackHands
  kGaze = 19,        // headset -> PC: Gaze, once per headset frame while StreamConfig.tracking has kTrackGaze
  // Authentication, before anything else (nl_auth.h).
  kAuthPc = 20,      // PC -> headset, first message: AuthPc
  kAuthHeadset = 21, // headset -> PC: AuthHeadset
  kAuthConfirm = 22, // PC -> headset: AuthConfirm; the headset then sends HeadsetInfo
  kAudioSettings = 23,  // both ways: AudioSettings, the headset volume and microphone shared by the PC app and the headset menu
};

// The PC's sound volume on the headset and whether the microphone goes to the PC: one setting shown both in the PC
// app's audio tab and in the headset's game menu. The headset sends its values once connected (flags 0: it can take
// them), and again with kAudioByUser whenever its menu changes them; the PC sends the app's values after that first
// message and whenever they change in the app. While a headset takes them, the PC no longer scales its sound itself.
enum AudioSettingsFlags : uint32_t { kAudioByUser = 1u << 0 };
struct AudioSettings {
  uint32_t volume;              // percent, 0..100
  uint32_t mic;                 // 1: the microphone goes to the PC, 0: muted
  uint32_t flags;               // AudioSettingsFlags
};

// Audio: 48 kHz, signed 16-bit, interleaved, 10 ms blocks (480 frames). Raw PCM in this prototype: 1.5 Mb/s for
// stereo, small next to the video.
constexpr uint32_t kAudioRate = 48000;
constexpr uint32_t kAudioBlockFrames = 480;

enum Codec : uint32_t { kH264 = 1, kHevc = 2, kAv1 = 3 };

// Button bits in ControllerState::buttons.
enum Button : uint32_t {
  kBtnA = 1u << 0,          // A on the right controller, X on the left
  kBtnB = 1u << 1,          // B on the right controller, Y on the left
  kBtnMenu = 1u << 2,
  kBtnStickClick = 1u << 3,
  kBtnTriggerTouch = 1u << 4,
  kBtnStickTouch = 1u << 5,
  kBtnTriggerClick = 1u << 6,  // trigger value above 0.75
  kBtnGripClick = 1u << 7,     // squeeze value above 0.75
};

#pragma pack(push, 1)
struct Announce {          // UDP broadcast to kDiscoveryPort, once per second while no PC is connected
  uint32_t magic;
  uint16_t version;
  uint16_t tcp_port;
  char name[32];           // device model, e.g. "PICO 4 Pro"
  uint8_t headset_id[16];  // the headset app's random id (nl_control.h ConnectRequest): PCs skip headsets not paired
};

enum AuthResult : uint32_t { kAuthOk = 0, kAuthUnknownPc = 1 };
struct AuthPc {
  uint8_t pc_id[16];       // the NewLink PC app's id (nl_control.h PcAnnounce)
  uint8_t nonce[16];       // random
};
struct AuthHeadset {
  uint32_t result;         // AuthResult; kAuthUnknownPc: the headset closes the connection after this message
  uint8_t headset_id[16];
  uint8_t nonce[16];       // random
  uint8_t mac[32];         // nla::Proof(key, "nlp-hs", ...)
};
struct AuthConfirm {
  uint8_t mac[32];         // nla::Proof(key, "nlp-pc", ...)
};

enum HeadsetInfoFlags : uint16_t {
  // The headset's runtime enhances the video itself (PICO's super resolution) but drops that when the app's own GPU
  // work grows: the PC sharpens before encoding instead of the headset's shader. Older headsets send 0.
  kInfoSharpenOnPc = 1u << 0,
  // With kInfoSharpenOnPc, bits 8..15: the strength the headset's menu asks for, 1 + percent (0: not chosen, full).
  kInfoSharpenShift = 8,
};

struct HeadsetInfo {
  uint32_t magic;
  uint16_t version;
  uint16_t flags;               // HeadsetInfoFlags
  uint32_t recommended_width;   // per eye, from the OpenXR runtime
  uint32_t recommended_height;
  float refresh_hz;
  float fov[2][4];              // per eye: left, right, up, down angles in radians (OpenXR XrFovf, left/down < 0)
  float eye_offset[2][3];       // per eye: position relative to the head pose (metres); IPD = distance between them
  uint32_t codecs;              // bit (1 << Codec)
  char name[32];
};

enum AudioFlags : uint32_t {
  kAudioToHeadset = 1u << 0,    // the PC sends its sound (kAudio)
  kMicToPc = 1u << 1,           // the headset sends its microphone (kMicrophone)
  kMicNoNoiseSuppression = 1u << 2,  // lighter microphone processing: the headset still cancels the echo
};

struct StreamConfig {
  uint32_t codec;
  uint32_t width;               // per eye
  uint32_t height;
  float fps;
  uint32_t bitrate_kbps;        // per eye
  uint32_t audio;               // AudioFlags
  float fov[2][4];              // per eye, tangents left right up down of the picture as the PC renders it (0: unknown)
  uint32_t output_size;         // per eye, size the headset shows the picture at; larger than width: it upscales (0: width)
  // Edge compression (foveated encoding, see EdgeWarp below): 0 for a plain scaling of the whole picture.
  float warp_center;            // part of the picture (0..1, per axis) kept at the centre's density
  float warp_edge;              // density at the picture's border relative to the centre's (0..1)
  uint32_t color_mode;          // ColorMode, applied by the headset when it shows the picture
  // Sharpening the headset applies to the picture, 1 + strength in percent (1..101); 0: not set, the headset's default.
  uint32_t sharpen;
  uint32_t saturation;          // saturated colour mode: HSV saturation factor in percent; 0: PICO's 140
  uint32_t mode;                // StreamMode
  uint32_t tracking;            // TrackingFlags the PC wants (Face, Body messages); 0 from older PCs
  uint32_t super_resolution;    // SuperResolution: PICO's compositor super resolution; 0 from older PCs (headset's default)
};

// PICO's compositor super resolution of the video (XR_PICO_layer_settings), chosen in the PC app's video tab.
//   NGSR: PICO's neural variant, the sharpest and the lightest for the headset (the default);
//   GSR: Snapdragon Game Super Resolution, softer and heavier;
//   off: the picture as decoded, the headset app's own sharpening and upscaling.
enum SuperResolution : uint32_t { kSrDefault = 0, kSrOff = 1, kSrGsr = 2, kSrNgsr = 3 };

enum TrackingFlags : uint32_t {
  kTrackFace = 1u << 0,         // face expressions (and the eyes, as expression weights)
  kTrackEyes = 1u << 1,         // with kTrackFace: the eye weights follow the eye tracker (PICO's hybrid mode)
  kTrackBody = 1u << 2,         // body joints computed from the motion trackers
  kTrackHands = 1u << 3,        // hand joints (XR_EXT_hand_tracking), used while a controller is put down
  kTrackGaze = 1u << 4,         // where the eyes look (XR_EXT_eye_gaze_interaction), for the foveated encoding
};

// kModeVr: a picture per eye, rendered for the head pose (SteamVR). kModeDesktop: one picture (eye 0) of the PC's
// screen, width x height, which the headset shows on a virtual screen in front of the user.
enum StreamMode : uint32_t { kModeVr = 0, kModeDesktop = 1 };

enum PointerButton : uint32_t { kPointerLeft = 1u << 0, kPointerRight = 1u << 1, kPointerMiddle = 1u << 2 };

struct Pointer {
  float u, v;                   // where the ray hits the screen, 0..1 from the top-left; negative: it misses
  uint32_t buttons;             // PointerButton
  int32_t wheel;                // vertical wheel movement since the last Pointer, in 1/120 of a notch (up > 0)
  int32_t hwheel;               // horizontal (right > 0)
};

enum DesktopCommandKind : uint32_t { kDesktopNextScreen = 1, kDesktopQuit = 2, kDesktopSelectScreen = 3 };
struct DesktopCommand {
  uint32_t command;             // DesktopCommandKind
  uint32_t screen;              // kDesktopSelectScreen: 0-based index of the PC screen to show
};

struct DesktopInfo {
  uint32_t screen;              // 0-based index of the PC screen shown
  uint32_t screen_count;
  uint32_t width, height;       // that screen's size in pixels
  char name[32];                // UTF-8, e.g. "Screen 2"
};

// Colour rendering, the three choices of PICO Connect's colour enhancement setting, done the same way:
//   natural: the picture as rendered;
//   vivid: the linear colours widened by a gamut-stretching matrix (PICO's "rec2020" mode);
//   saturated: gamma 0.9, then the HSV saturation times 1.4 (PICO's "hsv1_4" mode).
enum ColorMode : uint32_t { kColorNatural = 0, kColorVivid = 1, kColorSaturated = 2 };

// Edge compression: the PC squeezes output_size pixels into width pixels per axis, keeping the centre (where the lens
// is sharp and the eye looks) close to 1:1 and compressing towards the borders; the headset undoes it. Each axis is
// mapped on its own, mirrored around the middle. With u the distance from the middle in the full picture (0..0.5)
// and h = center / 2, a = 0.5 - h: the encoded distance is k*u inside the centre, then k*h + k*t + (e*k - k)*t^2/(2a)
// with t = u - h, so the density falls smoothly from k to e*k at the border. k follows from the size ratio
// r = width / output_size: k = r / (center + (1 - center) * (1 + e) / 2).
// With k = 1 and the centre zone placed by Align, the centre is copied pixel for pixel (both resamplings land on pixel
// centres, so it stays as sharp as the render): CenterForOneToOne gives the centre size that makes k = 1 for a size ratio and border density.
//
// Foveated encoding: the centre zone can sit anywhere along the axis (c, 0..1 of the full picture) instead of the
// middle, where the eyes look. Each side keeps the centre's density over h, then falls to the border density over its
// own length a_side = (c or 1 - c) - h, with q_side = (e*k - k) / (2 a_side). The sides add up to the same encoded
// size wherever c is, so k does not change. Forward and Inverse with c = 0.5 are the mirrored mapping above.
struct EdgeWarp {
  float h = 0, a = 0, k = 1, q = 0, r = 1;   // q = (e*k - k) / (2a)
  float center = 0, edge = 0;
  bool on = false;
  static float CenterForOneToOne(float edge, float r) { return edge < 1 ? (2 * r - 1 - edge) / (1 - edge) : 0; }
  static EdgeWarp Make(float center, float edge, float r) {
    EdgeWarp w;
    if (!(center > 0 && center < 1 && edge > 0 && edge <= 1 && r > 0 && r < 1)) return w;
    w.center = center;
    w.edge = edge;
    w.h = center / 2;
    w.a = 0.5f - w.h;
    w.k = r / (center + (1 - center) * (1 + edge) / 2);
    if (w.k > 0.999f && w.k < 1.001f) w.k = 1;   // exactly 1:1, not a hair off
    w.q = (edge * w.k - w.k) / (2 * w.a);
    w.r = r;
    w.on = w.k <= 1.0001f;   // never stretch the centre
    return w;
  }
  // Each side keeps at least this much of the picture beyond the centre zone: the density falls over it.
  static constexpr float kMinSide = 0.05f;   // 0.15 stopped a 30 % zone well before the top and bottom
  float ClampCenter(float c) const {
    const float lo = h + kMinSide, hi = 1 - lo;
    return lo >= hi ? 0.5f : c < lo ? lo : c > hi ? hi : c;
  }
  // The centre zone position nearest c where the centre is really copied pixel for pixel (as ALVR aligns its foveation
  // centre): with k = 1 the encoded pixel i reads the full picture's pixel i + px * (c - h) * (1 - e) / 2, which must be
  // a whole number, else both resamplings (PC and headset) interpolate between neighbours and the sharp zone goes soft.
  // An even number, so that the half-size chroma lines up too. px: full-picture size along the axis. Both ends call it
  // with the same values.
  float Align(float c, int px) const {
    if (!on || k != 1 || px <= 0 || edge >= 1) return c;
    const float step = 4.0f / (float(px) * (1 - edge));
    const float snapped = h + std::round((c - h) / step) * step;
    return snapped > h && snapped < 1 - h ? snapped : c;
  }
  // Encoded position (0..1) of the full-picture position u along an axis, centre zone at c (the headset's mapping).
  float Forward(float u, float c) const {
    const float s = u < c ? -1.0f : 1.0f;
    const float side = (s > 0 ? 1 - c : c) - h;
    const float qs = (edge * k - k) / (2 * side);
    const float d = u < c ? c - u : u - c, t = d > h ? d - h : 0.0f;
    const float g = k * (d < h ? d : h) + k * t + qs * t * t;
    return (Middle(c) + s * g) / r;
  }
  // Full-picture position of the encoded position v (0..1), centre zone at c (the PC's mapping).
  float Inverse(float v, float c) const {
    const float G = v * r - Middle(c);
    const float s = G < 0 ? -1.0f : 1.0f, g = G < 0 ? -G : G;
    const float side = (s > 0 ? 1 - c : c) - h;
    const float qs = (edge * k - k) / (2 * side);
    float d = g / k;
    if (g > k * h) {
      const float g2 = g - k * h, disc = k * k + 4 * qs * g2;
      d = h + 2 * g2 / (k + std::sqrt(disc > 0 ? disc : 0.0f));
    }
    return c + s * d;
  }
  // Encoded length (in full-picture units, times r) before the centre c: the left side.
  float Middle(float c) const { return k * h + k * (c - h) * (1 + edge) / 2; }
};

// Foveated encoding: VideoHeader.flags bit 1 says the centre zone of this frame sits at
// (reserved & 0xFF, reserved >> 8) / 255 of the full picture (x from the left, y from the top) instead of the
// middle. Only sent to a headset that sends Gaze messages.
constexpr uint8_t kVideoFovea = 1u << 1;
inline float FoveaCoord(uint8_t b) { return float(b) / 255.0f; }

struct AudioHeader {
  uint32_t sequence;            // block counter, to notice losses
  uint16_t channels;            // 2 for PC sound, 1 for the microphone
  uint16_t frames;
};

struct VideoHeader {
  uint8_t eye;                  // 0 left, 1 right
  uint8_t flags;                // bit 0: key frame
  uint16_t reserved;
  uint32_t frame;
  float pose[7];                // head pose the frame was rendered with (from a Tracking message)
  int64_t pose_time;            // Tracking::time of that pose
};

struct ControllerState {
  uint8_t flags;                // bit 0: active, bit 1: pose valid, bit 2: velocity valid
  uint8_t reserved[3];
  float pose[7];                // grip pose
  float aim[7];                 // aim pose
  float linear_velocity[3];
  float angular_velocity[3];
  uint32_t buttons;
  float trigger;
  float grip;
  float stick_x;
  float stick_y;
};

struct Tracking {
  int64_t time;                 // predicted display time the poses are for
  uint8_t head_flags;           // bit 0: pose valid, bit 1: velocity valid
  uint8_t reserved[3];
  float head[7];
  float head_linear_velocity[3];
  float head_angular_velocity[3];
  ControllerState hand[2];      // 0 left, 1 right
};

// Face expressions (0..1). Their layout depends on the source:
//   kFacePico: PICO's 72 weights, ARKit-style names then visemes, in the order PICO's runtime gives them (the order
//              the VRCFaceTracking module reads, vrcft/NewLinkModule.cs).
//   kFaceFb:   Meta's 70 weights in XrFaceExpression2FB order (XR_FB_face_tracking2: Meta Quest Pro), then 2 zeros.
// The eye fields came later: a headset that does not send them sends the struct without them (the PC zeroes them).
constexpr uint32_t kFaceWeights = 72;
constexpr uint32_t kFaceWeightsFb = 70;
struct Face {
  int64_t time;                 // headset time of the face sample
  uint32_t source;              // FaceSource
  uint32_t flags;               // bit 0: valid; bit 1: eye_dir valid; bit 2: the eye weights follow the eye tracker
  float weights[kFaceWeights];
  float laughing;               // probability, 0..1 (PICO only)
  // Where each eye looks (0 left, 1 right), as a unit direction in the head's space (OpenXR view space: x right, y
  // up, -z ahead), from a per-eye tracker (XR_FB_eye_tracking_social). Valid with flags bit 1.
  float eye_dir[2][3];
};
enum FaceSource : uint32_t { kFacePico = 1, kFaceFb = 2 };
constexpr uint32_t kFaceFlagValid = 1u << 0, kFaceFlagEyeDir = 1u << 1, kFaceFlagEyeWeights = 1u << 2;
// Size of a Face from a headset that sends no eye fields.
constexpr uint32_t kFaceSizeV1 = 8 + 4 + 4 + kFaceWeights * 4 + 4;

// Body joints: the 24 joints of XR_BD_body_tracking (XrBodyJointBD order: pelvis, left hip, right hip, spine 1, left
// knee, ... left hand, right hand), in the same space as Tracking.
constexpr uint32_t kBodyJoints = 24;
struct BodyJoint {
  uint32_t flags;               // bit 0: orientation valid, bit 1: position valid, bit 2: orientation tracked,
                                // bit 3: position tracked (XrSpaceLocationFlags)
  float pose[7];
};
struct Body {
  int64_t time;
  uint32_t flags;               // bit 0: valid, bit 1: all joints tracked
  uint32_t joint_count;         // kBodyJoints
  BodyJoint joints[kBodyJoints];
};

// Hand joints: the 26 joints of XR_EXT_hand_tracking (XrHandJointEXT order: palm, wrist, thumb metacarpal ... little
// tip), in the same space as Tracking. A hand counts as tracked only while it is active (flags bit 0); the PC then
// shows it in place of that controller as long as the controller itself has no valid pose.
constexpr uint32_t kHandJoints = 26;
struct HandJoint {
  uint32_t flags;               // XrSpaceLocationFlags (bits 0..3, as BodyJoint)
  float pose[7];
  float radius;                 // metres
};
struct Hands {
  int64_t time;
  uint32_t flags[2];            // 0 left, 1 right; bit 0: the hand is tracked now
  uint32_t joint_count;         // kHandJoints
  HandJoint joints[2][kHandJoints];
};

// Where the eyes look: the combined gaze direction in the head's space (OpenXR view space: x right, y up, -z ahead),
// for Tracking::time of the same frame.
struct Gaze {
  int64_t time;
  uint32_t flags;               // bit 0: the direction is valid (eyes tracked)
  float dir[3];
};

struct Haptics {
  uint8_t hand;
  uint8_t reserved[3];
  float amplitude;              // 0..1
  float duration_s;
  float frequency;              // Hz, 0 for the runtime's default
};

struct Ping { uint64_t pc_time_ns; };
struct Pong { uint64_t pc_time_ns; int64_t headset_time; };

struct Stats {
  uint32_t frames_received;     // during the last second, both eyes
  uint32_t frames_decoded;      // both eyes
  uint32_t frames_shown;        // left eye pictures shown at least once
  uint32_t frames_replaced;     // left eye pictures decoded but replaced by a newer one before being shown
  float decode_ms;              // average, input queued -> picture ready
  float network_kbps;
  // Slack: time between a picture being ready and the headset frame that shows it (left eye). The PC moves its
  // frame timing so that the minimum stays small but positive: later costs latency, earlier risks replaced pictures.
  float slack_min_ms;
  float slack_avg_ms;
  float slack_p05_ms;           // 5th and 95th percentiles: the PC aims the 5th percentile at a small margin
  float slack_p95_ms;
};
#pragma pack(pop)

}  // namespace nlp
