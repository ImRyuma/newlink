// NewLink control channel between the NewLink PC app and the NewLink headset app. Shared by the headset (C++);
// the PC side is src/service/headset-control.js, which must match these layouts.
//
// It lets the headset's panel find the PCs, reconnect to the last one and ask it to start SteamVR. The video stream
// itself stays on the driver's connection (nl_protocol.h). Every connection is made from the PC, so the PC needs no
// inbound firewall rule:
//   1. The PC app broadcasts a PcAnnounce on UDP kPcAnnouncePort once per second.
//   2. The headset lists the PCs it hears. For the PC the user picks, or the last PC it used, it answers the
//      announcement with a ConnectRequest sent back to the announcing socket (Windows lets unicast replies to a
//      broadcast through for a few seconds).
//   3. The PC app connects to the headset on TCP ConnectRequest::control_port and sends Hello; then both sides
//      exchange the messages below, framed as [u8 type][u32 payload length, little endian][payload].
//   4. Right after Hello, the PC proves it is paired with the headset (kAuth, nl_auth.h) or, for a headset it does
//      not know, asks to pair (kPairStart): the headset shows a 6-digit code, the user types it in the NewLink PC app
//      and the PC sends the pairing key masked with a value derived from the code (kPairConfirm). Three wrong codes
//      and the headset draws a new one. Until then the headset sends nothing but pairing messages and keep-alives and
//      the PC starts nothing for it. The key then also authenticates the stream (nl_protocol.h kAuthPc).
// Not encrypted: the channel stays on the local network.
#pragma once
#include <cstddef>
#include <cstdint>

namespace nlc {

constexpr uint32_t kPcMagic = 0x43504C4E;       // "NLPC"
constexpr uint32_t kHeadsetMagic = 0x53484C4E;  // "NLHS"
constexpr uint16_t kVersion = 2;
constexpr uint16_t kPcAnnouncePort = 9946;
constexpr uint16_t kControlPort = 9945;
constexpr uint32_t kMaxPayload = 4096;

enum PcFlags : uint32_t {
  kSteamVrRunning = 1u << 0,
  kStreaming = 1u << 1,      // the NewLink driver streams to a headset
};

enum Type : uint8_t {
  kKeepAlive = 0,     // both ways, no payload, every 2 s: a side that hears nothing for 10 s closes the connection
  kHello = 1,         // PC -> headset, first message: Hello
  kStatus = 2,        // PC -> headset, after Hello and whenever it changes: Status
  kLaunch = 3,        // headset -> PC: Launch
  kLaunchResult = 4,  // PC -> headset: LaunchResult
  kCapabilities = 5,  // headset -> PC, right after Hello and again when it changes: Capabilities (ignored by older PCs)
  kTelemetry = 6,     // headset -> PC, once a second while connected: Telemetry (ignored by older PCs)
  // Pairing and authentication (nl_auth.h), right after Hello.
  kAuth = 7,          // PC -> headset: Auth, the PC has a key for this headset
  kAuthReply = 8,     // headset -> PC: AuthReply
  kAuthConfirm = 9,   // PC -> headset: AuthConfirm; the headset then sends Capabilities
  kPairStart = 10,    // PC -> headset: PairStart, the PC has no key for this headset (or the headset forgot it)
  kPairChallenge = 11,// headset -> PC: PairChallenge, a code is shown on the headset
  kPairConfirm = 12,  // PC -> headset: PairConfirm, from the code the user typed
  kPairResult = 13,   // headset -> PC: PairResult; paired: the headset then sends Capabilities
};

enum AuthResult : uint32_t { kAuthOk = 0, kAuthUnknownPc = 1 };
enum PairOutcome : uint32_t { kPaired = 0, kWrongCode = 1, kNewCode = 2 };

// Capabilities::features. The low 32 bits: OpenXR extensions the headset's runtime offers; the high 32 bits: what
// this headset app does with the NewLink stream. A PC that does not know a bit ignores it.
enum Feature : uint64_t {
  kFeatHandTracking = 1ull << 0,        // XR_EXT_hand_tracking
  kFeatEyeGaze = 1ull << 1,             // XR_EXT_eye_gaze_interaction
  kFeatFaceTrackingFb = 1ull << 2,      // XR_FB_face_tracking2
  kFeatFaceTrackingHtc = 1ull << 3,     // XR_HTC_facial_tracking
  kFeatBodyTrackingFb = 1ull << 4,      // XR_FB_body_tracking
  kFeatRefreshRate = 1ull << 5,         // XR_FB_display_refresh_rate
  kFeatPassthroughFb = 1ull << 6,       // XR_FB_passthrough
  kFeatFoveationFb = 1ull << 7,         // XR_FB_foveation
  kFeatPicoLayerSettings = 1ull << 8,   // XR_PICO_layer_settings: PICO's compositor super resolution and sharpening
  kFeatFbLayerSettings = 1ull << 9,     // XR_FB_composition_layer_settings
  kFeatPerformanceSettings = 1ull << 10,// XR_EXT_performance_settings
  kFeatBdController = 1ull << 11,       // XR_BD_controller_interaction: PICO controllers
  kFeatTouchPlus = 1ull << 12,          // XR_META_touch_controller_plus: Quest 3 controllers
  kFeatBodyTrackingBd = 1ull << 13,     // XR_BD_body_tracking: body joints from the motion trackers (PICO)
  kFeatFaceTrackingPico = 1ull << 14,   // XR_PICO_eye_tracking with PICO's face data (PICO 4 Pro / Enterprise)
  kFeatLocalDimming = 1ull << 15,       // XR_META_local_dimming: the backlight dims behind dark areas (Quest Pro)
  kFeatColorSpaceFb = 1ull << 16,       // XR_FB_color_space: the compositor converts from the colour space we name
  kFeatEdgeWarp = 1ull << 32,           // undoes the edge compression (StreamConfig.warp_*)
  kFeatColorModes = 1ull << 33,         // applies StreamConfig.color_mode
  kFeatAudioOut = 1ull << 34,           // plays the PC's sound
  kFeatMicrophone = 1ull << 35,         // sends its microphone
  kFeatSharpen = 1ull << 36,            // applies StreamConfig.sharpen
  kFeatSaturation = 1ull << 37,         // applies StreamConfig.saturation
  kFeatSuperResolution = 1ull << 38,    // applies StreamConfig.super_resolution (PICO's runtime: off, GSR, NGSR)
  kFeatAudioSettings = 1ull << 39,      // shares its menu's volume and microphone with the PC (kAudioSettings)
};

enum Target : uint32_t { kSteamVr = 1, kDesktop = 2 };
enum Result : uint32_t { kStarted = 0, kAlreadyRunning = 1, kFailed = 2, kUnsupported = 3 };

#pragma pack(push, 1)
struct PcAnnounce {        // UDP broadcast, PC -> kPcAnnouncePort
  uint32_t magic;          // kPcMagic
  uint16_t version;
  uint16_t reserved;
  uint8_t pc_id[16];       // random, kept by the PC app, identifies the PC across IP changes
  uint32_t flags;          // PcFlags
  char name[48];           // computer name, UTF-8, zero-terminated
};

struct ConnectRequest {    // UDP, headset -> the announcing socket
  uint32_t magic;          // kHeadsetMagic
  uint16_t version;
  uint16_t control_port;   // TCP port the headset listens on
  uint8_t pc_id[16];       // the PC asked to connect
  uint8_t headset_id[16];  // random, kept by the headset app
  char name[32];           // headset model
};

struct Hello {             // kHello
  uint8_t pc_id[16];
  uint32_t flags;          // PcFlags
  char name[48];
};

struct Auth {              // kAuth
  uint8_t nonce[16];       // random
};

struct AuthReply {         // kAuthReply
  uint32_t result;         // AuthResult (kAuthUnknownPc: the PC forgets its key and asks to pair)
  uint8_t nonce[16];       // random
  uint8_t mac[32];         // nla::Proof(key, "nlc-hs", pc_id, headset_id, PC nonce, headset nonce)
};

struct AuthConfirm {       // kAuthConfirm
  uint8_t mac[32];         // nla::Proof(key, "nlc-pc", ...)
};

struct PairStart {         // kPairStart
  uint8_t nonce[16];
};

struct PairChallenge {     // kPairChallenge, again with a new nonce when the code changes
  uint8_t nonce[16];
  uint32_t tries;          // codes the PC may still try with this one
};

struct PairConfirm {       // kPairConfirm; the code (6 ASCII digits) is the HMAC key
  uint8_t mac[32];         // nla::Proof(code, "pair-pc", ...)
  uint8_t masked_key[32];  // the new key XOR nla::Proof(code, "pair-mask", ...)
};

struct PairResult {        // kPairResult
  uint32_t result;         // PairOutcome; kNewCode: a PairChallenge follows
  uint32_t tries;          // kWrongCode: tries left with this code
  uint8_t mac[32];         // kPaired: nla::Proof(new key, "pair-hs", ...)
};

struct Status {            // kStatus
  uint32_t flags;          // PcFlags
};

struct Launch {            // kLaunch
  uint32_t target;         // Target
};

struct LaunchResult {      // kLaunchResult
  uint32_t target;
  uint32_t result;         // Result
};

// What the headset is and can do, so the PC app shows only the settings that apply and keeps one settings profile
// per headset (ConnectRequest::headset_id). Strings are UTF-8, zero-terminated; unknown numbers are 0. Later versions
// only append fields: the PC reads the size it knows.
struct Capabilities {      // kCapabilities
  uint16_t version;        // 1
  uint16_t app_version_code;
  char app_version[16];    // versionName of the headset app
  char manufacturer[24];   // ro.product.manufacturer
  char model[32];          // ro.product.model
  char runtime[32];        // XrInstanceProperties::runtimeName
  uint16_t runtime_major, runtime_minor;
  uint32_t runtime_patch;
  char system[32];         // XrSystemProperties::systemName
  uint32_t vendor_id;      // XrSystemProperties::vendorId
  uint32_t recommended_width, recommended_height;   // per eye
  uint32_t codecs;         // bit (1 << nlp::Codec) the decoder takes
  uint64_t features;       // Feature
  uint32_t refresh_count;  // entries used in refresh_rates
  float refresh_rates[8];  // Hz, from XR_FB_display_refresh_rate (0 entries without it)
  uint32_t wifi_mhz;       // Wi-Fi frequency of the headset's connection (2412..2484: 2.4 GHz, 5170..5895: 5 GHz)
  int32_t wifi_rssi_dbm;
  uint32_t wifi_link_mbps;
};
static_assert(sizeof(Capabilities) == 220, "Capabilities layout is shared with src/service/headset-control.js");
static_assert(offsetof(Capabilities, system) == 116 && offsetof(Capabilities, features) == 164 &&
              offsetof(Capabilities, refresh_rates) == 176 && offsetof(Capabilities, wifi_mhz) == 208, "offsets");

// The headset's state, read with the standard Android APIs (no root, no adb, no developer mode), and the NewLink
// stream as the headset sees it. The PC app shows it and hands it to the VR Performance Logger. Unknown values:
// -1 for the signed small fields, 0 for the others. Later versions only append fields.
struct Telemetry {         // kTelemetry
  uint16_t version;        // 1
  int8_t battery_pct;      // 0..100
  int8_t charging;         // 0 on battery, 1 plugged in
  int16_t battery_temp_dc; // battery temperature, tenths of a degree C (-1: unknown)
  int8_t thermal_status;   // PowerManager.THERMAL_STATUS_*: 0 none, 1 light, 2 moderate, 3 severe, 4 critical,
                           // 5 emergency, 6 shutdown
  uint8_t streaming;       // 1 while pictures of the NewLink stream arrive
  uint32_t wifi_mhz;       // frequency of the Wi-Fi connection
  int32_t wifi_rssi_dbm;   // signal (0: unknown)
  uint32_t wifi_tx_mbps;   // link speeds
  uint32_t wifi_rx_mbps;
  float display_hz;        // refresh rate of the headset's display
  float fps_shown;         // display frames that showed a new picture, per second
  float decode_ms;         // average decode time
  float network_mbps;      // stream data received
  float slack_p05_ms;      // margin before the display deadline (5th percentile): low or negative = late pictures
  uint32_t frames_received, frames_replaced;   // in the last second
};
static_assert(sizeof(Telemetry) == 52, "Telemetry layout is shared with src/service/headset-control.js");
#pragma pack(pop)

}  // namespace nlc
