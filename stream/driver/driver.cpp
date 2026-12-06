// NewLink SteamVR driver: a PICO headset streamed by NewLink's own server (no PICO software on the PC).
//
// - HMD in direct mode: SteamVR's compositor renders into textures this driver creates; on Present the eye images are
//   copied, converted to NV12 and encoded (one hardware encoder per eye), then sent to the headset's stock streaming
//   app, which decodes, reprojects and displays them.
// - Controllers appear as Oculus Touch controllers, so games already have bindings for them.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <openvr_driver.h>

#include <algorithm>
#include <cctype>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "hand_pose.h"
#include "server.h"

using Microsoft::WRL::ComPtr;
using namespace vr;
using newlink::StreamServer;
using newlink::TrackedPose;

namespace {

void Log(const std::string& s) {
  if (VRDriverLog()) VRDriverLog()->Log(("[NewLink] " + s + "\n").c_str());
}

constexpr char kSection[] = "driver_newlink";

// NewLink's own files, in %LOCALAPPDATA%\NewLink (shared with the PC app, src/service/engine.js):
// - driver-settings.txt: the stream settings, written by the app ("key=value" lines), read once when SteamVR starts.
//   The app no longer writes them into steamvr.vrsettings; values found there (older versions, or set by hand for
//   development) are used when the file lacks them.
// - driver-state.txt: what this driver remembers between starts (the last headset's model and field of view).
// - session.txt: written by the app while a headset is connected to it (see ShouldActivate).
// - driver-status.txt: whether this driver took the headset in the running SteamVR, for the app.
std::string NewLinkDir() {
  char dir[MAX_PATH] = "";
  const DWORD n = GetEnvironmentVariableA("LOCALAPPDATA", dir, MAX_PATH);
  return n && n < MAX_PATH ? std::string(dir) + "\\NewLink\\" : std::string();
}

std::map<std::string, std::string> ReadKeyValues(const std::string& path) {
  std::map<std::string, std::string> kv;
  if (path.empty()) return kv;
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return kv;
  char line[1024];
  while (std::fgets(line, sizeof line, f)) {
    std::string l(line);
    while (!l.empty() && (l.back() == '\n' || l.back() == '\r' || l.back() == ' ')) l.pop_back();
    const size_t eq = l.find('=');
    if (eq == 0 || eq == std::string::npos) continue;
    kv[l.substr(0, eq)] = l.substr(eq + 1);
  }
  std::fclose(f);
  return kv;
}

void WriteKeyValues(const std::string& path, const std::map<std::string, std::string>& kv) {
  if (path.empty()) return;
  const std::string tmp = path + ".tmp";
  FILE* f = std::fopen(tmp.c_str(), "wb");
  if (!f) return;
  bool ok = true;
  for (const auto& [k, v] : kv) ok = ok && std::fprintf(f, "%s=%s\n", k.c_str(), v.c_str()) >= 0;
  if (std::fclose(f) == 0 && ok) MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
}

std::map<std::string, std::string> g_settings;   // driver-settings.txt, loaded by Provider::Init
std::map<std::string, std::string> g_state;      // driver-state.txt, loaded by Provider::Init

std::string SettingString(const char* key, const char* def) {
  const auto it = g_settings.find(key);
  if (it != g_settings.end()) return it->second.empty() ? std::string(def) : it->second;
  char buf[256] = {};
  EVRSettingsError e = VRSettingsError_None;
  VRSettings()->GetString(kSection, key, buf, sizeof buf, &e);
  return e == VRSettingsError_None && buf[0] ? std::string(buf) : std::string(def);
}

// What the driver remembers (driver-state.txt). Values older versions kept in steamvr.vrsettings are read there once
// and moved over by SaveState.
std::string StateString(const char* key) {
  const auto it = g_state.find(key);
  if (it != g_state.end()) return it->second;
  char buf[256] = {};
  EVRSettingsError e = VRSettingsError_None;
  VRSettings()->GetString(kSection, key, buf, sizeof buf, &e);
  return e == VRSettingsError_None ? std::string(buf) : std::string();
}

void SaveState(const char* key, const std::string& value) {
  g_state[key] = value;
  WriteKeyValues(NewLinkDir().empty() ? std::string() : NewLinkDir() + "driver-state.txt", g_state);
  EVRSettingsError e = VRSettingsError_None;
  char buf[8];
  VRSettings()->GetString(kSection, key, buf, sizeof buf, &e);
  if (e == VRSettingsError_None) VRSettings()->RemoveKeyInSection(kSection, key, nullptr);
}

// Whether the driver's start was asked by NewLink, read only from steamvr.vrsettings (written by the PC app there,
// with steamvr/forcedDriver).
std::string VrSettingString(const char* section, const char* key) {
  char buf[256] = {};
  EVRSettingsError e = VRSettingsError_None;
  VRSettings()->GetString(section, key, buf, sizeof buf, &e);
  return e == VRSettingsError_None ? std::string(buf) : std::string();
}

// SteamVR loads this driver only while it is enabled in its add-ons (driver_newlink/enable): the user turns it off there
// to use another streaming app, and NewLink's PC app warns while it is off. When the PC app starts SteamVR itself it
// sets steamvr/forcedDriver to "newlink" right before, so NewLink's headset wins over another enabled HMD driver for
// that start; the driver takes the setting back at once (the user's own value is kept in
// driver_newlink/forcedDriverBefore). The app dates its request (driver_newlink/forcedAt): a flag left behind (a start
// that never came, or one kept by an older version) is taken back too, but does not make this start NewLink's.
// Returns whether this start was NewLink's.
int SettingInt(const char* key, int def);

constexpr long long kForcedMaxAgeSec = 240;   // a Steam restart before the start (src/service/steamvr.js) takes ~1.5 min

bool TakeBackForcedDriver() {
  char buf[64] = {};
  EVRSettingsError e = VRSettingsError_None;
  VRSettings()->GetString("steamvr", "forcedDriver", buf, sizeof buf, &e);
  if (e != VRSettingsError_None || std::string(buf) != "newlink") return false;
  const long long age = static_cast<long long>(std::time(nullptr)) - std::atoll(VrSettingString(kSection, "forcedAt").c_str());
  const std::string before = VrSettingString(kSection, "forcedDriverBefore");
  if (before.empty()) VRSettings()->RemoveKeyInSection("steamvr", "forcedDriver", nullptr);
  else VRSettings()->SetString("steamvr", "forcedDriver", before.c_str());
  VRSettings()->RemoveKeyInSection(kSection, "forcedAt", nullptr);
  if (age >= -60 && age <= kForcedMaxAgeSec) return true;
  Log("took back a leftover NewLink start request (" + std::to_string(age) + " s old)");
  return false;
}

// Whether this SteamVR is NewLink's: started by the PC app (started_by_newlink, TakeBackForcedDriver), or started by
// hand while the PC app has a headset connected (session.txt, refreshed every few seconds by the app), or the
// development setting alwaysActivate. Otherwise the driver stays out: no headset, no controllers, no GPU work, no
// network or audio, so Index, VIVE, Quest Link, Virtual Desktop or Steam Link users keep their SteamVR as it is.
constexpr long long kSessionMaxAgeSec = 20;

bool ShouldActivate(bool started_by_newlink, std::string* why) {
  if (started_by_newlink) { *why = "started by NewLink"; return true; }
  if (SettingString("alwaysActivate", "0") == "1") { *why = "alwaysActivate setting"; return true; }
  const auto session = ReadKeyValues(NewLinkDir().empty() ? std::string() : NewLinkDir() + "session.txt");
  const auto at = session.find("at");
  if (at != session.end()) {
    const long long age = static_cast<long long>(std::time(nullptr)) - std::atoll(at->second.c_str());
    if (age >= -60 && age <= kSessionMaxAgeSec) {
      const auto h = session.find("headset");
      *why = "NewLink app connected to " + (h != session.end() && !h->second.empty() ? h->second : std::string("a headset"));
      return true;
    }
  }
  *why = "started outside NewLink and no headset connected to the NewLink app";
  return false;
}

// For the PC app: whether this driver took the headset in the SteamVR that runs now (engine.js readDriverActive).
void WriteDriverStatus(bool active) {
  if (NewLinkDir().empty()) return;
  WriteKeyValues(NewLinkDir() + "driver-status.txt", {{"active", active ? "1" : "0"},
                                                      {"pid", std::to_string(GetCurrentProcessId())},
                                                      {"at", std::to_string(static_cast<long long>(std::time(nullptr)))}});
}

// Status icons in SteamVR's window: NewLink's own drawings (resources/icons, made by stream/tools/make_icons.py), one
// per device state, in the set of the headset connected (IconSetFor). Each has a "_2x" twin that SteamVR picks on
// high-DPI screens. An empty set removes them: SteamVR then shows its plain "H" or "C".
void SetStatusIcons(PropertyContainerHandle_t c, const std::string& set, const std::string& device) {
  const std::string base = "{newlink}/icons/" + set + "_" + device + "_";
  const struct { ETrackedDeviceProperty prop; const char* state; } icons[] = {
      {Prop_NamedIconPathDeviceOff_String, "off"},
      {Prop_NamedIconPathDeviceSearching_String, "searching"},
      {Prop_NamedIconPathDeviceSearchingAlert_String, "searching_alert"},
      {Prop_NamedIconPathDeviceReady_String, "ready"},
      {Prop_NamedIconPathDeviceReadyAlert_String, "ready_alert"},
      {Prop_NamedIconPathDeviceNotReady_String, "error"},
      {Prop_NamedIconPathDeviceStandby_String, "standby"},
      {Prop_NamedIconPathDeviceAlertLow_String, "ready_low"},
  };
  for (const auto& i : icons) {
    if (set.empty()) VRProperties()->EraseProperty(c, i.prop);
    else VRProperties()->SetStringProperty(c, i.prop, (base + i.state + ".png").c_str());
  }
}

std::string Lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char ch) { return char(std::tolower(ch)); });
  return s;
}
bool Has(const std::string& s, const char* part) { return s.find(part) != std::string::npos; }

// Headset families. Each has its own pair of controllers in SteamVR (controller type, input profile, render models),
// picked from the model the headset app reports (StreamServer::headset_model). Changing headsets during one SteamVR
// session changes the controllers shown: the pair of the headset that left is disconnected, never removed (SteamVR
// cannot remove a device), and the new headset's pair is added the first time it is needed. The headset stays one
// SteamVR device, whose name, icons, IPD and projection follow the headset connected (Hmd::Retarget).
enum Family { kPico = 0, kQuest = 1, kVive = 2, kFamilyCount };
struct FamilyInfo {
  const char* hmd_model;
  const char* serial[2];   // left, right
  const char* manufacturer;
  const char* controller_type;
  const char* input_profile;
};
// PICO: NewLink's own render models and input profile (resources/rendermodels, converted from the WebXR Input Profiles
// registry's MIT-licensed models by stream/tools/convert_webxr_controllers.py; resources/input): nothing of PICO
// Connect is used. The controller type is PICO's own, so the community bindings made for PICO controllers apply, and
// the profile falls back to each game's Touch bindings.
// Quest: the Touch render models and input profile of SteamVR's own Oculus driver, which ship with SteamVR; games
// have bindings for them. The controller poses are already in the Touch frame (GripToTouchPose, server.cpp).
// VIVE (Focus 3, XR Elite, Focus Vision: one controller for all three): its buttons are laid out like Touch, so it
// uses the Touch controller type and input profile, and games' Touch bindings apply. Not checked on a VIVE yet: the
// render model is a stand-in (SteamVR's Quest 3 Touch Plus) until NewLink's own Focus 3 models are converted from the
// WebXR Input Profiles (htc-vive-focus-3), and the grip offset is PICO's (docs/adding-a-headset.md).
constexpr FamilyInfo kFamilies[kFamilyCount] = {
    {"PICO (NewLink)", {"NewLink-Left", "NewLink-Right"}, "PICO", "pico_controller",
     "{newlink}/input/newlink_pico_controller_profile.json"},
    {"Quest (NewLink)", {"NewLink-Quest-Left", "NewLink-Quest-Right"}, "Oculus", "oculus_touch",
     "{oculus}/input/touch_profile.json"},
    {"VIVE (NewLink)", {"NewLink-VIVE-Left", "NewLink-VIVE-Right"}, "HTC", "oculus_touch",
     "{oculus}/input/touch_profile.json"},
};
const char* const kFamilyNames[kFamilyCount] = {"PICO", "Quest", "VIVE"};

Family FamilyOf(const std::string& model) {
  const std::string m = Lower(model);
  if (Has(m, "quest") || Has(m, "oculus") || Has(m, "meta")) return kQuest;
  if (Has(m, "vive") || Has(m, "htc")) return kVive;
  return kPico;   // unknown: PICO, as before
}
// NewLink's icon drawings (make_icons.py): one set per headset look, each with that headset's controllers. The Quest 1
// uses the Quest 2's. Every VIVE (Focus 3, XR Elite, Focus Vision) has its own headset and the Focus 3's controllers,
// which they share.
std::string IconSetFor(const std::string& model) {
  const std::string m = Lower(model);
  switch (FamilyOf(model)) {
    case kQuest:
      if (Has(m, "pro")) return "questpro";
      if (Has(m, "3s") || Has(m, "3 s")) return "quest3s";
      if (Has(m, "quest 3") || Has(m, "quest3")) return "quest3";
      return "quest2";
    case kVive:
      if (Has(m, "xr elite") || Has(m, "xr series") || Has(m, "xrelite")) return "vivexrelite";
      if (Has(m, "focus vision") || Has(m, "focusvision")) return "vivefocusvision";
      return "vivefocus3";
    default:
      return Has(m, "ultra") ? "pico4ultra" : "pico4";
  }
}
struct ControllerLook {
  std::string model_number, render_model, icon_set;
};
ControllerLook LookOf(const std::string& model, int side) {
  const std::string m = Lower(model);
  const bool left = side == 0;
  const std::string hand = left ? "left" : "right", Hand = left ? "Left" : "Right";
  if (FamilyOf(model) == kQuest) {
    // SteamVR's render model names (resources/rendermodels): Touch Plus for the Quest 3 and 3S.
    const char *name = "Quest", *rm = "oculus_quest_controller_";
    if (Has(m, "pro")) name = "Quest Pro", rm = "oculus_quest_pro_controller_";
    else if (Has(m, "quest 3") || Has(m, "quest3")) name = "Quest 3", rm = "oculus_quest_plus_controller_";
    else if (Has(m, "quest 2") || Has(m, "quest2")) name = "Quest 2", rm = "oculus_quest2_controller_";
    return {std::string(name) + " (" + Hand + " Controller)", rm + hand, IconSetFor(model)};
  }
  if (FamilyOf(model) == kVive)   // stand-in render model, see kFamilies
    return {"VIVE Focus 3 (" + Hand + " Controller)", "oculus_quest_plus_controller_" + hand, IconSetFor(model)};
  const bool ultra = Has(m, "ultra");
  return {std::string(ultra ? "PICO 4 Ultra" : "PICO 4") + " (" + Hand + " Controller)",
          std::string("{newlink}newlink_") + (ultra ? "pico4ultra" : "pico4") + "_controller_" + hand, IconSetFor(model)};
}

// The last headset model connected, kept in the settings: SteamVR starts with that headset's devices. Drivers older
// than the headset switch kept only "iconSet".
std::string LastModel() {
  const std::string m = StateString("headsetModel");
  if (!m.empty()) return m;
  return StateString("iconSet") == "pico4ultra" ? "PICO 4 Ultra" : "PICO 4";
}

int SettingInt(const char* key, int def) {
  const auto it = g_settings.find(key);
  if (it != g_settings.end()) {
    char* end = nullptr;
    const long v = std::strtol(it->second.c_str(), &end, 10);
    return end && end != it->second.c_str() ? int(v) : def;
  }
  EVRSettingsError e = VRSettingsError_None;
  int v = VRSettings()->GetInt32(kSection, key, &e);
  return e == VRSettingsError_None ? v : def;
}

HmdQuaternion_t Quat(const float q[4]) { return HmdQuaternion_t{q[3], q[0], q[1], q[2]}; }

void MatrixToPose(const HmdMatrix34_t& m, TrackedPose& t) {
  const float(*a)[4] = m.m;
  float tr = a[0][0] + a[1][1] + a[2][2];
  float w, x, y, z;
  if (tr > 0) {
    float s = std::sqrt(tr + 1.0f) * 2;
    w = 0.25f * s; x = (a[2][1] - a[1][2]) / s; y = (a[0][2] - a[2][0]) / s; z = (a[1][0] - a[0][1]) / s;
  } else if (a[0][0] > a[1][1] && a[0][0] > a[2][2]) {
    float s = std::sqrt(1.0f + a[0][0] - a[1][1] - a[2][2]) * 2;
    w = (a[2][1] - a[1][2]) / s; x = 0.25f * s; y = (a[0][1] + a[1][0]) / s; z = (a[0][2] + a[2][0]) / s;
  } else if (a[1][1] > a[2][2]) {
    float s = std::sqrt(1.0f + a[1][1] - a[0][0] - a[2][2]) * 2;
    w = (a[0][2] - a[2][0]) / s; x = (a[0][1] + a[1][0]) / s; y = 0.25f * s; z = (a[1][2] + a[2][1]) / s;
  } else {
    float s = std::sqrt(1.0f + a[2][2] - a[0][0] - a[1][1]) * 2;
    w = (a[1][0] - a[0][1]) / s; x = (a[0][2] + a[2][0]) / s; y = (a[1][2] + a[2][1]) / s; z = 0.25f * s;
  }
  t.q[0] = x; t.q[1] = y; t.q[2] = z; t.q[3] = w;
  t.p[0] = a[0][3]; t.p[1] = a[1][3]; t.p[2] = a[2][3];
  t.valid = true;
}

DriverPose_t MakePose(const TrackedPose& t, bool connected, const float fallback_pos[3]) {
  DriverPose_t p{};
  p.qWorldFromDriverRotation.w = p.qDriverFromHeadRotation.w = 1;
  p.deviceIsConnected = connected;
  p.poseIsValid = connected;
  p.result = connected ? TrackingResult_Running_OK : TrackingResult_Uninitialized;
  if (t.valid || t.timestamp_ns) {
    p.qRotation = Quat(t.q);
    for (int i = 0; i < 3; i++) {
      p.vecPosition[i] = t.p[i];
      p.vecVelocity[i] = t.lin_vel[i];
      p.vecAngularVelocity[i] = t.ang_vel[i];
    }
  } else {
    p.qRotation.w = 1;
    for (int i = 0; i < 3; i++) p.vecPosition[i] = fallback_pos[i];
  }
  return p;
}

// ---------------------------------------------------------------------------------------------------------------
class Hmd : public ITrackedDeviceServerDriver, public IVRDisplayComponent, public IVRDriverDirectModeComponent {
 public:
  explicit Hmd(StreamServer* s, int eye_size, int fps) : s_(s), eye_(eye_size), fps_(fps) {}
  uint32_t id() const { return id_; }

  EVRInitError Activate(uint32_t id) override {
    id_ = id;
    PropertyContainerHandle_t c = VRProperties()->TrackedDeviceToPropertyContainer(id);
    const std::string model = LastModel();
    VRProperties()->SetStringProperty(c, Prop_ModelNumber_String, kFamilies[FamilyOf(model)].hmd_model);
    VRProperties()->SetStringProperty(c, Prop_ManufacturerName_String, "NewLink");
    // Same tracking system as the controllers and body trackers ("oculus", as Virtual Desktop and Quest Link name
    // theirs): Space Calibrator calibrates per tracking system, so the headset and controllers must be in one, and
    // calibrations made under those streamers then carry over.
    VRProperties()->SetStringProperty(c, Prop_TrackingSystemName_String, "oculus");
    VRProperties()->SetStringProperty(c, Prop_RenderModelName_String, "generic_hmd");
    SetStatusIcons(c, IconSetFor(model), "headset");
    VRProperties()->SetFloatProperty(c, Prop_UserIpdMeters_Float, s_->ipd());
    VRProperties()->SetFloatProperty(c, Prop_UserHeadToEyeDepthMeters_Float, 0.0f);
    VRProperties()->SetFloatProperty(c, Prop_DisplayFrequency_Float, float(fps_));
    VRProperties()->SetFloatProperty(c, Prop_SecondsFromVsyncToPhotons_Float, 0.005f);
    VRProperties()->SetBoolProperty(c, Prop_IsOnDesktop_Bool, false);
    VRProperties()->SetBoolProperty(c, Prop_HasDisplayComponent_Bool, true);
    VRProperties()->SetBoolProperty(c, Prop_HasDriverDirectModeComponent_Bool, true);
    VRProperties()->SetBoolProperty(c, Prop_DriverDirectModeSendsVsyncEvents_Bool, true);
    VRProperties()->SetBoolProperty(c, Prop_DeviceProvidesBatteryStatus_Bool, false);
    VRProperties()->SetBoolProperty(c, Prop_DisplaySupportsMultipleFramerates_Bool, false);
    VRProperties()->SetBoolProperty(c, Prop_BlockServerShutdown_Bool, false);
    // Tracking universe: without one SteamVR has no chaperone working set, so tools that move the play space
    // (OVR Advanced Settings' space drag and turn, calibrators) fail to commit. Default 12, the universe the PICO
    // Connect driver keeps its room in: both track from the headset's own floor origin.
    VRProperties()->SetUint64Property(c, Prop_CurrentUniverseId_Uint64, uint64_t(std::max(1, SettingInt("universeId", 12))));
    // The compositor must use the GPU our textures live on.
    if (ID3D11Device* d = s_->device()) {
      ComPtr<IDXGIDevice> dx;
      ComPtr<IDXGIAdapter> ad;
      DXGI_ADAPTER_DESC desc{};
      if (SUCCEEDED(d->QueryInterface(IID_PPV_ARGS(&dx))) && SUCCEEDED(dx->GetAdapter(&ad)) && SUCCEEDED(ad->GetDesc(&desc))) {
        uint64_t luid = (uint64_t(uint32_t(desc.AdapterLuid.HighPart)) << 32) | desc.AdapterLuid.LowPart;
        VRProperties()->SetUint64Property(c, Prop_GraphicsAdapterLuid_Uint64, luid);
      }
    }
    running_ = true;
    vsync_ = std::thread([this] { VsyncLoop(); });
    return VRInitError_None;
  }

  void Deactivate() override {
    running_ = false;
    if (vsync_.joinable()) vsync_.join();
    id_ = k_unTrackedDeviceIndexInvalid;
  }
  // Releases the textures shared with the compositor (Provider::Cleanup), so that the D3D11 device can go before
  // SteamVR unloads the driver.
  void ReleaseGpu() {
    running_ = false;
    if (vsync_.joinable()) vsync_.join();
    std::lock_guard<std::mutex> l(mu_);
    sets_.clear();
    sync_tex_.Reset();
    sync_handle_ = 0;
    layer_count_ = 0;
  }
  void EnterStandby() override {}
  void* GetComponent(const char* name) override {
    if (!std::strcmp(name, IVRDisplayComponent_Version)) return static_cast<IVRDisplayComponent*>(this);
    if (!std::strcmp(name, IVRDriverDirectModeComponent_Version)) return static_cast<IVRDriverDirectModeComponent*>(this);
    return nullptr;
  }
  void DebugRequest(const char*, char* r, uint32_t n) override { if (n) r[0] = 0; }
  // No velocity for the headset: SteamVR then renders exactly at the pose the headset sent, which the headset uses
  // to reproject the picture. With velocities SteamVR renders at a pose extrapolated a few milliseconds ahead that
  // the headset does not know, and the picture shakes whenever the head turns.
  DriverPose_t GetPose() override {
    DriverPose_t p = MakePose(s_->head(), true, kStandPos);
    for (int i = 0; i < 3; i++) p.vecVelocity[i] = p.vecAngularVelocity[i] = 0;
    return p;
  }

  void UpdatePose() {
    if (id_ == k_unTrackedDeviceIndexInvalid) return;
    VRServerDriverHost()->TrackedDevicePoseUpdated(id_, GetPose(), sizeof(DriverPose_t));
  }

  // IVRDisplayComponent
  void GetWindowBounds(int32_t* x, int32_t* y, uint32_t* w, uint32_t* h) override { *x = 0; *y = 0; *w = uint32_t(eye_ * 2); *h = uint32_t(eye_); }
  bool IsDisplayOnDesktop() override { return false; }
  bool IsDisplayRealDisplay() override { return false; }
  void GetRecommendedRenderTargetSize(uint32_t* w, uint32_t* h) override { *w = uint32_t(eye_); *h = uint32_t(eye_); }
  void GetEyeOutputViewport(EVREye e, uint32_t* x, uint32_t* y, uint32_t* w, uint32_t* h) override {
    *x = e == Eye_Left ? 0 : uint32_t(eye_); *y = 0; *w = uint32_t(eye_); *h = uint32_t(eye_);
  }
  void GetProjectionRaw(EVREye e, float* l, float* r, float* t, float* b) override {
    const int eye = e == Eye_Left ? 0 : 1;
    newlink::Fov f = s_->fov(eye);
    {
      std::lock_guard<std::mutex> g(mu_);
      projection_[eye] = f;
    }
    s_->SetRenderFov(eye, f);
    // OpenVR's "top" is the tangent of the lower edge and its "bottom" that of the upper edge (GetProjectionMatrix
    // maps "bottom" to the top of the picture): swapping them flips an asymmetric field of view upside down.
    *l = f.left; *r = f.right; *t = f.down; *b = f.up;
  }

  // A headset connected (maybe another one than before, see Family): the headset device takes its name, icons, IPD
  // and field of view. SteamVR asked for the projection once at start; a different one is pushed to it.
  void Retarget(const std::string& model) {
    if (id_ == k_unTrackedDeviceIndexInvalid) return;
    PropertyContainerHandle_t c = VRProperties()->TrackedDeviceToPropertyContainer(id_);
    VRProperties()->SetStringProperty(c, Prop_ModelNumber_String, kFamilies[FamilyOf(model)].hmd_model);
    SetStatusIcons(c, IconSetFor(model), "headset");
    VRProperties()->SetFloatProperty(c, Prop_UserIpdMeters_Float, s_->ipd());
    newlink::Fov f[2] = {s_->fov(0), s_->fov(1)};
    bool changed = false;
    {
      std::lock_guard<std::mutex> g(mu_);
      for (int e = 0; e < 2; e++) {
        const newlink::Fov& p = projection_[e];
        auto close_to = [](float a, float b) { return std::fabs(a - b) <= 0.005f * std::fabs(b); };   // within 0.5 %
        if (!close_to(f[e].left, p.left) || !close_to(f[e].right, p.right) || !close_to(f[e].up, p.up) || !close_to(f[e].down, p.down))
          changed = true;
      }
      if (changed) projection_[0] = f[0], projection_[1] = f[1];
    }
    if (!changed) return;
    HmdRect2_t r[2];
    for (int e = 0; e < 2; e++) {
      r[e].vTopLeft.v[0] = f[e].left;
      r[e].vTopLeft.v[1] = f[e].down;      // same convention as GetProjectionRaw
      r[e].vBottomRight.v[0] = f[e].right;
      r[e].vBottomRight.v[1] = f[e].up;
      // Not passed to SetRenderFov: what SteamVR really renders with comes with each frame (SubmitLayer), and that
      // is what the headset is told.
    }
    VRServerDriverHost()->SetDisplayProjectionRaw(id_, r[0], r[1]);
    VRServerDriverHost()->VendorSpecificEvent(id_, VREvent_LensDistortionChanged, {}, 0);
    char b[160];
    std::snprintf(b, sizeof b, "headset field of view changed: %.3f %.3f %.3f %.3f (tangents, left eye)", f[0].left,
                  f[0].right, f[0].up, f[0].down);
    Log(b);
  }
  DistortionCoordinates_t ComputeDistortion(EVREye, float u, float v) override {
    DistortionCoordinates_t d{};
    d.rfRed[0] = d.rfGreen[0] = d.rfBlue[0] = u;
    d.rfRed[1] = d.rfGreen[1] = d.rfBlue[1] = v;
    return d;
  }
  bool ComputeInverseDistortion(HmdVector2_t* out, EVREye, uint32_t, float u, float v) override { out->v[0] = u; out->v[1] = v; return true; }

  // IVRDriverDirectModeComponent
  void CreateSwapTextureSet(uint32_t pid, const SwapTextureSetDesc_t* d, SwapTextureSet_t* out) override {
    ID3D11Device* dev = s_->device();
    if (!dev) return;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = d->nWidth;
    td.Height = d->nHeight;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT(d->nFormat);
    td.SampleDesc.Count = d->nSampleCount ? d->nSampleCount : 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
    auto set = std::make_shared<SwapSet>();
    set->pid = pid;
    for (int i = 0; i < 3; i++) {
      if (FAILED(dev->CreateTexture2D(&td, nullptr, &set->tex[i]))) { Log("CreateSwapTextureSet failed"); return; }
      ComPtr<IDXGIResource> r;
      set->tex[i].As(&r);
      HANDLE h = nullptr;
      r->GetSharedHandle(&h);
      set->handle[i] = SharedTextureHandle_t(h);
      out->rSharedTextureHandles[i] = set->handle[i];
    }
    out->unTextureFlags = 0;
    std::lock_guard<std::mutex> l(mu_);
    for (auto h : set->handle) sets_[h] = set;
  }
  void DestroySwapTextureSet(SharedTextureHandle_t h) override {
    std::lock_guard<std::mutex> l(mu_);
    auto it = sets_.find(h);
    if (it == sets_.end()) return;
    auto set = it->second;
    for (auto x : set->handle) sets_.erase(x);
  }
  void DestroyAllSwapTextureSets(uint32_t pid) override {
    std::lock_guard<std::mutex> l(mu_);
    for (auto it = sets_.begin(); it != sets_.end();) it = it->second->pid == pid ? sets_.erase(it) : std::next(it);
  }
  void GetNextSwapTextureSetIndex(SharedTextureHandle_t h[2], uint32_t (*idx)[2]) override {
    std::lock_guard<std::mutex> l(mu_);
    for (int e = 0; e < 2; e++) {
      auto it = sets_.find(h[e]);
      if (it == sets_.end()) { (*idx)[e] = 0; continue; }
      auto& s = *it->second;
      s.next = (s.next + 1) % 3;
      (*idx)[e] = s.next;
    }
  }
  void SubmitLayer(const SubmitLayerPerEye_t (&eye)[2]) override {
    std::lock_guard<std::mutex> l(mu_);
    if (layer_count_ >= kMaxLayers) return;
    StreamServer::FrameLayer& L = layers_[layer_count_];
    for (int e = 0; e < 2; e++) {
      auto it = sets_.find(eye[e].hTexture);
      L.tex[e] = it == sets_.end() ? nullptr : it->second->tex[IndexOf(*it->second, eye[e].hTexture)].Get();
      L.bounds[e][0] = eye[e].bounds.uMin; L.bounds[e][1] = eye[e].bounds.uMax;
      L.bounds[e][2] = eye[e].bounds.vMin; L.bounds[e][3] = eye[e].bounds.vMax;
    }
    if (layer_count_ == 0) {   // the scene layer: its pose and the projection it was rendered with
      MatrixToPose(eye[0].mHmdPose, frame_pose_);
      frame_fov_ok_ = ProjectionToFov(eye[0].mProjection, &frame_fov_[0]) && ProjectionToFov(eye[1].mProjection, &frame_fov_[1]);
    }
    layer_count_++;
  }
  void Present(SharedTextureHandle_t sync) override {
    StreamServer::FrameLayer layers[kMaxLayers];
    int count;
    TrackedPose pose;
    newlink::Fov fov[2];
    bool fov_ok;
    {
      std::lock_guard<std::mutex> l(mu_);
      count = layer_count_;
      for (int i = 0; i < count; i++) layers[i] = layers_[i];
      pose = frame_pose_;
      fov[0] = frame_fov_[0]; fov[1] = frame_fov_[1];
      fov_ok = frame_fov_ok_;
      layer_count_ = 0;
    }
    if (count == 0) return;
    if (fov_ok) FollowRenderFov(fov);
    ID3D11Device* dev = s_->device();
    ComPtr<IDXGIKeyedMutex> km;
    if (sync && dev) {
      if (sync != sync_handle_) {
        sync_tex_.Reset();
        dev->OpenSharedResource(HANDLE(sync), IID_PPV_ARGS(&sync_tex_));
        sync_handle_ = sync;
      }
      if (sync_tex_) sync_tex_.As(&km);
    }
    if (km && km->AcquireSync(0, 100) != S_OK) return;
    s_->SubmitFrame(layers, count, pose);
    if (km) km->ReleaseSync(0);
  }

 private:
  struct SwapSet {
    uint32_t pid = 0;
    ComPtr<ID3D11Texture2D> tex[3];
    SharedTextureHandle_t handle[3] = {};
    uint32_t next = 0;
  };
  static int IndexOf(const SwapSet& s, SharedTextureHandle_t h) { for (int i = 0; i < 3; i++) if (s.handle[i] == h) return i; return 0; }

  // Tangents of an OpenVR projection matrix (as GetProjectionMatrix builds it from GetProjectionRaw's l r t b, where
  // t is the lower edge and b the upper one): m00 = 2/(r-l), m02 = (r+l)/(r-l), m11 = 2/(b-t), m12 = (b+t)/(b-t),
  // m32 = -1. False when the compositor gave none (zeros) or another kind.
  static bool ProjectionToFov(const HmdMatrix44_t& p, newlink::Fov* f) {
    const float(*m)[4] = p.m;
    if (!(m[0][0] > 0.01f) || !(m[1][1] > 0.01f) || std::fabs(m[3][2] + 1.0f) > 0.01f) return false;
    f->left = (m[0][2] - 1) / m[0][0];
    f->right = (m[0][2] + 1) / m[0][0];
    f->down = (m[1][2] - 1) / m[1][1];
    f->up = (m[1][2] + 1) / m[1][1];
    return f->left < f->right && f->down < f->up;
  }

  // The scene was rendered with `f`: when it is not what the headset was told, the headset is told (the picture is
  // then shown with the field of view it really has, instead of stretched). Logged on each change.
  void FollowRenderFov(const newlink::Fov (&f)[2]) {
    auto close_to = [](float a, float b) { return std::fabs(a - b) <= 0.002f * std::max(1.0f, std::fabs(b)); };
    bool same = true;
    for (int e = 0; e < 2; e++)
      same = same && close_to(f[e].left, followed_[e].left) && close_to(f[e].right, followed_[e].right) &&
             close_to(f[e].up, followed_[e].up) && close_to(f[e].down, followed_[e].down);
    if (same && followed_set_) return;
    followed_[0] = f[0]; followed_[1] = f[1];
    followed_set_ = true;
    for (int e = 0; e < 2; e++) s_->SetRenderFov(e, f[e]);
    const newlink::Fov d = s_->fov(0);
    char b[220];
    std::snprintf(b, sizeof b, "scene rendered with field of view %.3f %.3f %.3f %.3f (tangents, left eye); headset's %.3f %.3f %.3f %.3f%s",
                  f[0].left, f[0].right, f[0].up, f[0].down, d.left, d.right, d.up, d.down,
                  close_to(f[0].left, d.left) && close_to(f[0].right, d.right) && close_to(f[0].up, d.up) && close_to(f[0].down, d.down)
                      ? "" : " (apps started before the headset connected keep the old one)");
    Log(b);
  }

  void VsyncLoop() {
    // The vsync follows the headset's frames (FramePacer), or a steady clock with frameSync off.
    newlink::SetStreamingThread(THREAD_PRIORITY_TIME_CRITICAL, L"NewLink vsync");
    int64_t next = newlink::FramePacer::Now();
    while (running_) {
      int64_t period = s_->frame_period_ns();
      next = s_->frame_sync() ? s_->pacer().Next(next, period) : next + period;
      newlink::FramePacer::SleepUntil(next);
      VRServerDriverHost()->VsyncEvent(0);
    }
  }

  static constexpr float kStandPos[3] = {0.0f, 1.6f, 0.0f};
  StreamServer* s_;
  int eye_, fps_;
  uint32_t id_ = k_unTrackedDeviceIndexInvalid;
  std::atomic<bool> running_{false};
  std::thread vsync_;
  std::mutex mu_;
  std::map<SharedTextureHandle_t, std::shared_ptr<SwapSet>> sets_;
  static constexpr int kMaxLayers = 8;
  StreamServer::FrameLayer layers_[kMaxLayers];
  int layer_count_ = 0;
  TrackedPose frame_pose_;
  newlink::Fov frame_fov_[2];       // the scene layer's projection (SubmitLayer), under mu_
  bool frame_fov_ok_ = false;
  newlink::Fov followed_[2];        // last one told to the headset (FollowRenderFov, Present thread)
  bool followed_set_ = false;
  newlink::Fov projection_[2];   // the one SteamVR renders with (GetProjectionRaw, Retarget), under mu_
  SharedTextureHandle_t sync_handle_ = 0;
  ComPtr<ID3D11Texture2D> sync_tex_;
};

// ---------------------------------------------------------------------------------------------------------------
// Controller button bits of the NewLink headset app: nlp::Button bits (from OpenXR actions, no guessing).
struct ButtonBits {
  uint32_t trigger_click = 0, trigger_touch = 0, stick_touch = 0, stick_click = 0, a_x = 0, b_y = 0, menu = 0;
  uint32_t a_x_touch = 0, b_y_touch = 0;
};
ButtonBits AppButtonBits() {
  ButtonBits b;
  b.trigger_click = nlp::kBtnTriggerClick;
  b.trigger_touch = nlp::kBtnTriggerTouch;
  b.stick_touch = nlp::kBtnStickTouch;
  b.stick_click = nlp::kBtnStickClick;
  b.a_x = nlp::kBtnA;
  b.b_y = nlp::kBtnB;
  b.menu = nlp::kBtnMenu;
  b.a_x_touch = b.b_y_touch = 0;
  return b;
}


// ---------------------------------------------------------------------------------------------------------------
// Body trackers: SteamVR trackers on body points, placed on the joints of the skeleton the headset computes from its
// motion trackers (XR_BD_body_tracking, nlp::Body). Each point the user picked in NewLink is one tracker with the
// SteamVR role VRChat and other apps use for it.
struct BodyPoint {
  const char* name;     // NewLink's setting name (bodyPoints.<name>), sent as driver_newlink.bodyTrackers
  int joint;            // XrBodyJointBD
  const char* serial;
  const char* role;     // SteamVR tracker role; empty: none
};
constexpr BodyPoint kBodyPoints[] = {
    {"waist", 0, "NewLink-Waist", "TrackerRole_Waist"},
    {"chest", 9, "NewLink-Chest", "TrackerRole_Chest"},
    {"hips", 1, "NewLink-LeftHip", ""},
    {"hips", 2, "NewLink-RightHip", ""},
    {"knees", 4, "NewLink-LeftKnee", "TrackerRole_LeftKnee"},
    {"knees", 5, "NewLink-RightKnee", "TrackerRole_RightKnee"},
    {"ankles", 7, "NewLink-LeftFoot", "TrackerRole_LeftFoot"},
    {"ankles", 8, "NewLink-RightFoot", "TrackerRole_RightFoot"},
    {"shoulders", 16, "NewLink-LeftShoulder", "TrackerRole_LeftShoulder"},
    {"shoulders", 17, "NewLink-RightShoulder", "TrackerRole_RightShoulder"},
    {"elbows", 18, "NewLink-LeftElbow", "TrackerRole_LeftElbow"},
    {"elbows", 19, "NewLink-RightElbow", "TrackerRole_RightElbow"},
    {"wrists", 20, "NewLink-LeftWrist", "TrackerRole_LeftWrist"},
    {"wrists", 21, "NewLink-RightWrist", "TrackerRole_RightWrist"},
};

class BodyTracker : public ITrackedDeviceServerDriver {
 public:
  BodyTracker(StreamServer* s, const BodyPoint& p) : s_(s), p_(p) {}
  EVRInitError Activate(uint32_t id) override {
    id_ = id;
    PropertyContainerHandle_t c = VRProperties()->TrackedDeviceToPropertyContainer(id);
    VRProperties()->SetStringProperty(c, Prop_ModelNumber_String, "NewLink body tracker");
    VRProperties()->SetStringProperty(c, Prop_ManufacturerName_String, "NewLink");
    VRProperties()->SetStringProperty(c, Prop_TrackingSystemName_String, "oculus");   // same space as the headset
    // Its own input profile, with no buttons and no priority: with the Vive Tracker's (priority 6, the only profile
    // that has one), SteamVR's binding window for an app picked "Vive Tracker (Chest)" over the controllers.
    VRProperties()->SetStringProperty(c, Prop_ControllerType_String, "newlink_body_tracker");
    VRProperties()->SetStringProperty(c, Prop_InputProfilePath_String, "{newlink}/input/newlink_body_tracker_profile.json");
    VRProperties()->SetStringProperty(c, Prop_RenderModelName_String, "generic_tracker");
    VRProperties()->SetInt32Property(c, Prop_DeviceClass_Int32, TrackedDeviceClass_GenericTracker);
    VRProperties()->SetInt32Property(c, Prop_ControllerRoleHint_Int32, TrackedControllerRole_OptOut);
    VRProperties()->SetBoolProperty(c, Prop_DeviceProvidesBatteryStatus_Bool, false);
    return VRInitError_None;
  }
  void Deactivate() override { id_ = k_unTrackedDeviceIndexInvalid; }
  void EnterStandby() override {}
  void* GetComponent(const char*) override { return nullptr; }
  void DebugRequest(const char*, char* r, uint32_t n) override { if (n) r[0] = 0; }
  DriverPose_t GetPose() override {
    TrackedPose t = s_->body_joint(p_.joint);
    // Shown as switched off once the joint has had no valid pose for a moment (Motion Trackers off, body tracking
    // stopped): games such as VRChat then leave full body tracking instead of keeping trackers frozen in place.
    const auto now = std::chrono::steady_clock::now();
    if (t.valid) last_valid_ = now;
    const bool connected = last_valid_.time_since_epoch().count() != 0 && now - last_valid_ < std::chrono::milliseconds(1500);
    if (connected != connected_) {
      connected_ = connected;
      Log(std::string("body tracker ") + p_.serial + (connected ? " on" : " off"));
    }
    static const float kNowhere[3] = {0, 0, 0};
    DriverPose_t p = MakePose(t, connected, kNowhere);
    p.poseIsValid = t.valid;
    p.result = !connected ? TrackingResult_Uninitialized
               : t.valid ? TrackingResult_Running_OK : TrackingResult_Running_OutOfRange;
    return p;
  }
  void Update() {
    if (id_ != k_unTrackedDeviceIndexInvalid)
      VRServerDriverHost()->TrackedDevicePoseUpdated(id_, GetPose(), sizeof(DriverPose_t));
  }

 private:
  StreamServer* s_;
  BodyPoint p_;
  uint32_t id_ = k_unTrackedDeviceIndexInvalid;
  std::chrono::steady_clock::time_point last_valid_{};   // last valid pose of the joint (GetPose)
  bool connected_ = false;
};


// A PICO controller, or (hand = true) the hand that replaces it while it is put down. They are two devices with the
// same role: apps such as VRChat read the skeleton's tracking level once, and treat a fully tracked one as bare hands
// (no pointer, menu button or thumb sensing), so the controllers keep a partly tracked skeleton and the hands have
// their own, fully tracked. Only one of the pair is connected at a time.
class Controller : public ITrackedDeviceServerDriver {
 public:
  // family: its headset family (see Family); it is connected only while that family is `active` (hands: always).
  Controller(StreamServer* s, Family family, const std::string& model, const std::atomic<int>* active, int side,
             bool hand = false)
      : s_(s), family_(family), model_(model), active_(active), side_(side), hand_(hand), bits_(AppButtonBits()) {}

  EVRInitError Activate(uint32_t id) override {
    PropertyContainerHandle_t c = VRProperties()->TrackedDeviceToPropertyContainer(id);
    bool left = side_ == 0;
    // The models sit in the frame of the pose GripToTouchPose (server.cpp) reports, and their tip follows the aim.
    const FamilyInfo& f = kFamilies[family_];
    VRProperties()->SetStringProperty(c, Prop_ManufacturerName_String, f.manufacturer);
    VRProperties()->SetStringProperty(c, Prop_ControllerType_String, f.controller_type);
    VRProperties()->SetStringProperty(c, Prop_InputProfilePath_String, f.input_profile);
    VRProperties()->SetStringProperty(c, Prop_TrackingSystemName_String, "oculus");   // the headset's tracking system
    std::string model;
    {
      std::lock_guard<std::mutex> g(model_mu_);
      model = model_;
    }
    Style(c, LookOf(model, side_));
    VRProperties()->SetInt32Property(c, Prop_ControllerRoleHint_Int32, left ? TrackedControllerRole_LeftHand : TrackedControllerRole_RightHand);
    VRProperties()->SetInt32Property(c, Prop_DeviceClass_Int32, TrackedDeviceClass_Controller);
    VRProperties()->SetBoolProperty(c, Prop_DeviceProvidesBatteryStatus_Bool, false);
    auto* in = VRDriverInput();
    auto b = [&](const char* path, VRInputComponentHandle_t* h) { in->CreateBooleanComponent(c, path, h); };
    auto sc = [&](const char* path, VRInputComponentHandle_t* h, EVRScalarUnits u) {
      in->CreateScalarComponent(c, path, h, VRScalarType_Absolute, u);
    };
    b(left ? "/input/x/click" : "/input/a/click", &h_.ax);
    b(left ? "/input/x/touch" : "/input/a/touch", &h_.ax_touch);
    b(left ? "/input/y/click" : "/input/b/click", &h_.by);
    b(left ? "/input/y/touch" : "/input/b/touch", &h_.by_touch);
    b(left ? "/input/system/click" : "/input/system/click", &h_.menu);
    b("/input/joystick/click", &h_.stick_click);
    b("/input/joystick/touch", &h_.stick_touch);
    sc("/input/joystick/x", &h_.stick_x, VRScalarUnits_NormalizedTwoSided);
    sc("/input/joystick/y", &h_.stick_y, VRScalarUnits_NormalizedTwoSided);
    b("/input/trigger/click", &h_.trigger_click);
    b("/input/trigger/touch", &h_.trigger_touch);
    sc("/input/trigger/value", &h_.trigger, VRScalarUnits_NormalizedOneSided);
    sc("/input/grip/value", &h_.grip, VRScalarUnits_NormalizedOneSided);
    b("/input/grip/touch", &h_.grip_touch);
    // Hand skeleton (hand_pose.h): VRChat and other apps take finger curls and gestures from it.
    in->CreateSkeletonComponent(c, left ? "/input/skeleton/left" : "/input/skeleton/right",
                                left ? "/skeleton/hand/left" : "/skeleton/hand/right", "/pose/raw",
                                hand_ ? VRSkeletalTracking_Full : VRSkeletalTracking_Partial, nullptr, 0, &h_.skeleton);
    in->CreateHapticComponent(c, "/output/haptic", &h_.haptic);
    // Only now: the tracking thread (Update) uses the input components as soon as the id is set. A controller added
    // while SteamVR runs (another headset's, see Family) is activated while that thread already runs.
    id_ = id;
    return VRInitError_None;
  }
  void Deactivate() override { id_ = k_unTrackedDeviceIndexInvalid; }
  void EnterStandby() override {}
  void* GetComponent(const char*) override { return nullptr; }
  void DebugRequest(const char*, char* r, uint32_t n) override { if (n) r[0] = 0; }

  Family family() const { return family_; }
  bool hand() const { return hand_; }
  bool active() const { return hand_ || active_->load() == family_; }
  // Another model of its family connected (PICO 4 and PICO 4 Ultra): its name, render model and icons follow.
  void Restyle(const std::string& model) {
    {
      std::lock_guard<std::mutex> g(model_mu_);
      if (model == model_) return;
      model_ = model;
    }
    if (id_ != k_unTrackedDeviceIndexInvalid)
      Style(VRProperties()->TrackedDeviceToPropertyContainer(id_), LookOf(model, side_));
  }

  DriverPose_t GetPose() override {
    static const float kFallback[2][3] = {{-0.2f, 1.0f, -0.3f}, {0.2f, 1.0f, -0.3f}};
    if (!active()) return MakePose(TrackedPose{}, false, kFallback[side_]);   // another headset's controller
    TrackedPose hand_device;
    const bool hand_mode = s_->hand_mode(side_, &hand_device, hand_joints_);
    if (hand_) return hand_mode ? MakePose(hand_device, true, nullptr) : MakePose(TrackedPose{}, false, kFallback[side_]);
    TrackedPose t = s_->controller_pose(side_);
    return MakePose(t, t.valid && !hand_mode, kFallback[side_]);   // put down: its hand stands in
  }

  void Update() {
    if (id_ == k_unTrackedDeviceIndexInvalid) return;
    TrackedPose hand_device;
    const bool hand_mode = s_->hand_mode(side_, &hand_device, hand_joints_);
    if (hand_ && hand_mode) {
      UpdateHand(hand_device);
      return;
    }
    // The other device of the pair is in use, or this controller belongs to a headset not connected now: disconnected.
    if (hand_ || hand_mode || !active()) {
      VRServerDriverHost()->TrackedDevicePoseUpdated(id_, GetPose(), sizeof(DriverPose_t));
      // Its buttons are let go once: a press held at the switch (PICO's hand menu gesture fires the menu button then)
      // would stay down and open SteamVR's menu.
      if (!released_) ReleaseAll();
      last_buttons_ = ~0u;
      return;
    }
    if (released_) { released_ = false; back_ms_ = GetTickCount64(); }
    VRServerDriverHost()->TrackedDevicePoseUpdated(id_, GetPose(), sizeof(DriverPose_t));
    newlink::ControllerInput in = s_->controller_input(side_);
    auto* d = VRDriverInput();
    uint32_t s = in.buttons;
    d->UpdateBooleanComponent(h_.ax, (s & bits_.a_x) != 0, 0);
    d->UpdateBooleanComponent(h_.ax_touch, (s & (bits_.a_x_touch | bits_.a_x)) != 0, 0);
    d->UpdateBooleanComponent(h_.by, (s & bits_.b_y) != 0, 0);
    d->UpdateBooleanComponent(h_.by_touch, (s & (bits_.b_y_touch | bits_.b_y)) != 0, 0);
    // The menu button is ignored for half a second after the controller comes back from its hand.
    d->UpdateBooleanComponent(h_.menu, (s & bits_.menu) != 0 && GetTickCount64() - back_ms_ > 500, 0);
    d->UpdateBooleanComponent(h_.stick_click, (s & bits_.stick_click) != 0, 0);
    d->UpdateBooleanComponent(h_.stick_touch, (s & bits_.stick_touch) != 0 || std::fabs(in.joy_x) + std::fabs(in.joy_y) > 0.05f, 0);
    d->UpdateScalarComponent(h_.stick_x, in.joy_x, 0);
    d->UpdateScalarComponent(h_.stick_y, in.joy_y, 0);
    d->UpdateBooleanComponent(h_.trigger_click, (s & bits_.trigger_click) != 0 || in.trigger > 0.95f, 0);
    d->UpdateBooleanComponent(h_.trigger_touch, (s & bits_.trigger_touch) != 0 || in.trigger > 0.02f, 0);
    d->UpdateScalarComponent(h_.trigger, in.trigger, 0);
    d->UpdateScalarComponent(h_.grip, in.grip, 0);
    d->UpdateBooleanComponent(h_.grip_touch, in.grip > 0.1f, 0);
    // Fingers from the controller: thumb down when it touches a button or the stick, index from the trigger (a
    // little bent when only resting on it), the other three from the grip.
    if (h_.skeleton != k_ulInvalidInputComponentHandle) {
      newlink::FingerCurl f;
      const bool thumb = (s & (bits_.a_x | bits_.a_x_touch | bits_.b_y | bits_.b_y_touch | bits_.stick_touch |
                               bits_.stick_click)) != 0 || std::fabs(in.joy_x) + std::fabs(in.joy_y) > 0.05f;
      f.thumb = thumb ? 1.0f : 0.0f;
      const bool index_touch = (s & bits_.trigger_touch) != 0 || in.trigger > 0.02f;
      f.index = std::max(index_touch ? 0.25f : 0.0f, in.trigger);
      f.middle = f.ring = f.pinky = in.grip;
      vr::VRBoneTransform_t bones[newlink::kHandBones];
      newlink::BuildHand(side_ == 0, f, bones);
      d->UpdateSkeletonComponent(h_.skeleton, VRSkeletalMotionRange_WithController, bones, newlink::kHandBones);
      d->UpdateSkeletonComponent(h_.skeleton, VRSkeletalMotionRange_WithoutController, bones, newlink::kHandBones);
    }
  }

  // Hand mode (StreamServer::hand_mode): the controller's pose is made from the tracked hand, its skeleton is the
  // hand itself, a pinch is the trigger and a fist the grip; the other buttons are released.
  // Every button up, sticks and triggers at rest.
  void ReleaseAll() {
    auto* d = VRDriverInput();
    for (VRInputComponentHandle_t b : {h_.ax, h_.ax_touch, h_.by, h_.by_touch, h_.menu, h_.stick_click, h_.stick_touch,
                                       h_.trigger_click, h_.trigger_touch, h_.grip_touch})
      d->UpdateBooleanComponent(b, false, 0);
    for (VRInputComponentHandle_t sc : {h_.stick_x, h_.stick_y, h_.trigger, h_.grip}) d->UpdateScalarComponent(sc, 0, 0);
    released_ = true;
  }

  void UpdateHand(const TrackedPose& device) {
    released_ = false;
    VRServerDriverHost()->TrackedDevicePoseUpdated(id_, MakePose(device, true, nullptr), sizeof(DriverPose_t));
    float pinch = 0, fist = 0;
    newlink::HandGestures(hand_joints_, &pinch, &fist);
    auto* d = VRDriverInput();
    for (VRInputComponentHandle_t b : {h_.ax, h_.ax_touch, h_.by, h_.by_touch, h_.menu, h_.stick_click, h_.stick_touch})
      d->UpdateBooleanComponent(b, false, 0);
    d->UpdateScalarComponent(h_.stick_x, 0, 0);
    d->UpdateScalarComponent(h_.stick_y, 0, 0);
    d->UpdateBooleanComponent(h_.trigger_click, pinch > 0.95f, 0);
    d->UpdateBooleanComponent(h_.trigger_touch, pinch > 0.05f, 0);
    d->UpdateScalarComponent(h_.trigger, pinch, 0);
    d->UpdateScalarComponent(h_.grip, fist, 0);
    d->UpdateBooleanComponent(h_.grip_touch, fist > 0.1f, 0);
    if (h_.skeleton != k_ulInvalidInputComponentHandle) {
      vr::VRBoneTransform_t bones[newlink::kHandBones];
      newlink::BuildTrackedHand(side_ == 0, device.q, device.p, hand_joints_, bones);
      if (s_->separate_ring()) newlink::SeparateRing(side_ == 0, bones);
      d->UpdateSkeletonComponent(h_.skeleton, VRSkeletalMotionRange_WithController, bones, newlink::kHandBones);
      d->UpdateSkeletonComponent(h_.skeleton, VRSkeletalMotionRange_WithoutController, bones, newlink::kHandBones);
    }
    last_buttons_ = ~0u;   // the buttons are sent again when the controller comes back
  }

  void OnHaptic(VRInputComponentHandle_t h, float duration, float frequency, float amplitude) {
    if (h == h_.haptic) s_->Haptic(side_, amplitude, duration > 0 ? duration : 0.01f, frequency);
  }
  uint32_t id() const { return id_; }

 private:
  void Style(PropertyContainerHandle_t c, const ControllerLook& look) {
    VRProperties()->SetStringProperty(c, Prop_ModelNumber_String, look.model_number.c_str());
    VRProperties()->SetStringProperty(c, Prop_RenderModelName_String, look.render_model.c_str());
    SetStatusIcons(c, look.icon_set, side_ == 0 ? "left_controller" : "right_controller");
  }

  StreamServer* s_;
  Family family_;
  std::mutex model_mu_;
  std::string model_;                   // headset model its look comes from, under model_mu_
  const std::atomic<int>* active_;      // the family connected now (Provider)
  int side_;
  bool hand_;
  bool released_ = false;      // disconnected with every button let go
  uint64_t back_ms_ = 0;       // when the controller came back from its hand
  std::atomic<uint32_t> id_{k_unTrackedDeviceIndexInvalid};
  ButtonBits bits_;
  uint32_t last_buttons_ = 0;
  newlink::HandJointPose hand_joints_[newlink::kTrackedHandJoints];
  struct {
    VRInputComponentHandle_t ax, ax_touch, by, by_touch, menu, stick_click, stick_touch, stick_x, stick_y, trigger_click,
        trigger_touch, trigger, grip, grip_touch, haptic;
    VRInputComponentHandle_t skeleton = k_ulInvalidInputComponentHandle;
  } h_{};
};

// ---------------------------------------------------------------------------------------------------------------
class Provider : public IServerTrackedDeviceProvider {
 public:
  EVRInitError Init(IVRDriverContext* ctx) override {
    VR_INIT_SERVER_DRIVER_CONTEXT(ctx);
    const std::string dir = NewLinkDir();
    g_settings = ReadKeyValues(dir.empty() ? dir : dir + "driver-settings.txt");
    g_state = ReadKeyValues(dir.empty() ? dir : dir + "driver-state.txt");
    std::string why;
    active_ = ShouldActivate(TakeBackForcedDriver(), &why);
    WriteDriverStatus(active_);
    if (!active_) {
      // Loaded, but with nothing in it: SteamVR goes on with the user's other headset drivers.
      Log("inactive: " + why + ". Start SteamVR from NewLink (or connect the headset to the NewLink app first) to stream.");
      return VRInitError_None;
    }
    Log("SteamVR is NewLink's: " + why + (g_settings.empty() ? " (no driver-settings.txt: settings from steamvr.vrsettings)" : ""));
    newlink::ServerSettings s;
    s.frame_sync = SettingInt("frameSync", 1) != 0;
    s.headset_host = SettingString("headsetHost", "");
    // The PC app's session names the headset's address (its control channel connects out to it): the driver connects
    // out too, so no Windows Firewall rule is needed for vrserver.exe. Announcements stay the fallback.
    s.headset_address = [] {
      const auto session = ReadKeyValues(NewLinkDir().empty() ? std::string() : NewLinkDir() + "session.txt");
      const auto at = session.find("at"), addr = session.find("address");
      if (at == session.end() || addr == session.end()) return std::string();
      const long long age = static_cast<long long>(std::time(nullptr)) - std::atoll(at->second.c_str());
      return age >= -60 && age <= kSessionMaxAgeSec ? addr->second : std::string();
    };
    s.eye_size = SettingInt("eyeSize", 1472);
    s.encode_size = SettingInt("encodeSize", 0) / 16 * 16;   // decoders want a multiple of 16
    s.warp_center_pct = SettingInt("warpCenterPercent", 0);
    s.warp_edge_pct = SettingInt("warpEdgePercent", 25);
    s.sharpen_pct = SettingInt("sharpenPercent", -1);
    s.saturation_pct = SettingInt("saturationPercent", 0);
    s.super_resolution = newlink::SuperResolutionOf(SettingString("superResolution", ""));
    {
      const std::string m = SettingString("colorMode", "default");   // PICO Connect's names
      s.color_mode = m == "rec2020" ? nlp::kColorVivid : m == "hsv1_4" ? nlp::kColorSaturated : nlp::kColorNatural;
    }
    s.fps = SettingInt("refreshRate", 90);
    s.bitrate_kbps = SettingInt("bitrateKbps", 60000);
    s.adaptive_bitrate = SettingInt("adaptiveBitrate", 1) != 0;
    s.hevc = SettingString("codec", "hevc") != "h264";
    s.gpu_priority = std::clamp(SettingInt("gpuPriority", 7), -7, 7);
    s.fov_margin = 1.0f + float(std::clamp(SettingInt("fovMarginPercent", 0), 0, 20)) / 100.0f;
    s.min_qp = std::clamp(SettingInt("encoderMinQp", 10), 0, 51);
    s.ten_bit = SettingInt("tenBit", 1) != 0;
    s.encoder_api = SettingString("encoderApi", "auto");
    s.zone_qp = std::clamp(SettingInt("encoderZoneQp", -4), -20, 20);
    s.edge_qp = std::clamp(SettingInt("encoderEdgeQp", 6), -20, 20);
    s.nvenc_preset = std::clamp(SettingInt("encoderPreset", 1), 1, 7);
    s.audio_device = SettingString("audioDevice", "");
    s.mic_device = SettingString("micDevice", "");
    s.mic_noise_suppression = SettingInt("micNoiseSuppression", 1) != 0;
    s.headset_volume_pct = std::clamp(SettingInt("headsetVolume", 100), 0, 100);
    s.mic_volume_pct = std::clamp(SettingInt("micVolume", 100), 0, 200);
    s.mic_enabled = SettingInt("micEnabled", 1) != 0;
    // Face tracking: PICO Connect's modes (0 off, 1 face, 4 face and eyes) and transfer protocols (1, 2; the OSC one,
    // 0, is not done by this driver: VRCFaceTracking's port then).
    const int face = SettingInt("faceTracking", 0);
    if (face == 1 || face == 4) s.face_flags = nlp::kTrackFace | (face == 4 ? nlp::kTrackEyes : 0u);
    if (SettingInt("faceSend", 1) != 0) s.tracking |= s.face_flags;
    // Hand tracking: a controller put down is replaced by the hand the headset tracks.
    s.hand_tracking = SettingInt("handTracking", 0) != 0;
    if (s.hand_tracking) s.tracking |= nlp::kTrackHands;
    s.hand_smoothing_pct = std::clamp(SettingInt("handSmoothing", 30), 0, 100);
    s.separate_ring = SettingInt("handSeparateRing", 1) != 0;
    s.face_header = SettingInt("faceProtocol", 1) == 2;
    s.face_port = s.face_header ? 29765 : 29763;
    // Body points ("waist,knees,ankles"): one SteamVR tracker each, from the headset's body tracking.
    const std::string points = "," + SettingString("bodyTrackers", "") + ",";
    for (const BodyPoint& b : kBodyPoints)
      if (points.find("," + std::string(b.name) + ",") != std::string::npos) body_points_.push_back(&b);
    if (!body_points_.empty()) s.tracking |= nlp::kTrackBody;
    // Foveated encoding: with edge compression, the sharp centre zone follows the eyes (headsets with eye tracking).
    s.fovea_gaze = SettingInt("foveaGaze", 1) != 0;
    if (s.fovea_gaze && s.Warp().on) s.tracking |= nlp::kTrackGaze;
    server_ = std::make_unique<StreamServer>(s, [](const std::string& m) { Log(m); });
    // The last headset's field of view: SteamVR reads the projection once, now, before any headset connects.
    {
      newlink::Fov f[2];
      // headsetFovRaw: the display's own field of view, widened here by this start's margin. Older versions saved
      // only headsetFov, already widened by 5 %.
      const std::string raw = StateString("headsetFovRaw");
      const std::string saved = raw.empty() ? StateString("headsetFov") : raw;
      if (std::sscanf(saved.c_str(), "%f %f %f %f %f %f %f %f", &f[0].left, &f[0].right, &f[0].up, &f[0].down,
                      &f[1].left, &f[1].right, &f[1].up, &f[1].down) == 8 &&
          f[0].left < f[0].right && f[0].down < f[0].up && f[1].left < f[1].right && f[1].down < f[1].up) {
        if (!raw.empty())
          for (newlink::Fov& e : f) {
            e.left *= s.fov_margin; e.right *= s.fov_margin; e.up *= s.fov_margin; e.down *= s.fov_margin;
          }
        server_->SetDisplayFov(0, f[0]);
        server_->SetDisplayFov(1, f[1]);
        Log("field of view of the last headset: " + saved);
      }
    }
    server_->Start();
    hmd_ = std::make_unique<Hmd>(server_.get(), s.eye_size, s.fps);
    VRServerDriverHost()->TrackedDeviceAdded("NewLink-HMD", TrackedDeviceClass_HMD, hmd_.get());
    // The controllers of the last headset connected; another headset's are added when it connects (RunFrame).
    model_ = LastModel();
    family_ = FamilyOf(model_);
    AddControllers(Family(family_.load()), model_);
    // The hands that replace the controllers put down (hand tracking on when SteamVR starts).
    server_->set_hand_devices(s.hand_tracking);
    if (s.hand_tracking)
      for (int i = 0; i < 2; i++) {
        auto c = std::make_unique<Controller>(server_.get(), Family(family_.load()), model_, &family_, i, true);
        Controller* p = c.get();
        {
          std::lock_guard<std::mutex> g(ctrl_mu_);
          ctrl_.push_back(std::move(c));
        }
        VRServerDriverHost()->TrackedDeviceAdded(i == 0 ? "NewLink-HandLeft" : "NewLink-HandRight", TrackedDeviceClass_Controller, p);
      }
    for (const BodyPoint* b : body_points_) {
      // Its role, as SteamVR's "Manage trackers" would set it (steamvr.vrsettings, trackers section).
      if (*b->role) VRSettings()->SetString("trackers", (std::string("/devices/newlink/") + b->serial).c_str(), b->role);
      body_.push_back(std::make_unique<BodyTracker>(server_.get(), *b));
      VRServerDriverHost()->TrackedDeviceAdded(b->serial, TrackedDeviceClass_GenericTracker, body_.back().get());
    }
    if (!body_points_.empty()) Log("body tracking: " + std::to_string(body_points_.size()) + " trackers");
    running_ = true;
    tracker_ = std::thread([this] { TrackingLoop(); });
    Log("driver started (eye " + std::to_string(s.eye_size) + " px, " + std::to_string(s.fps) + " Hz, " +
        std::to_string(s.bitrate_kbps) + " kb/s per eye" + (s.headset_host.empty() ? ", headset at the NewLink app's address, else by discovery" : ", headset " + s.headset_host) + ")");
    return VRInitError_None;
  }
  void Cleanup() override {
    running_ = false;
    if (active_) Log("shutdown: started");
    if (tracker_.joinable()) tracker_.join();
    if (server_) server_->Stop();
    // Every D3D11 object goes now. Left to g_provider's destructor, they would be released while Windows unloads the
    // DLL, under the loader lock: NVIDIA's driver then waits forever when the device is destroyed, and SteamVR's
    // shutdown watchdog aborts vrserver after 10 s. SteamVR calls nothing on the devices after Cleanup.
    const auto t = std::chrono::steady_clock::now();
    if (hmd_) hmd_->ReleaseGpu();
    server_.reset();
    if (active_) {
      const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t).count();
      Log("shutdown: GPU objects released in " + std::to_string(ms) + " ms");
      Log("shutdown: done");
    }
    active_ = false;
    VR_CLEANUP_SERVER_DRIVER_CONTEXT();
  }
  const char* const* GetInterfaceVersions() override { return k_InterfaceVersions; }
  void RunFrame() override {
    if (!active_) return;
    // The PC app asks SteamVR to close (engine.js requestSteamVRQuit): closed the way SteamVR's own Exit does, so it
    // saves its settings and its apps are told, instead of the process being killed. Checked about once a second.
    if (++quit_check_ >= 60) {
      quit_check_ = 0;
      const std::string req = NewLinkDir().empty() ? std::string() : NewLinkDir() + "steamvr-quit.request";
      const auto kv = ReadKeyValues(req);
      const auto at = kv.find("at");
      if (at != kv.end()) {
        DeleteFileA(req.c_str());
        const long long age = static_cast<long long>(std::time(nullptr)) - std::atoll(at->second.c_str());
        if (age >= -60 && age <= 30 && hmd_ && hmd_->id() != k_unTrackedDeviceIndexInvalid) {
          Log("closing SteamVR as the NewLink app asked");
          VRServerDriverHost()->VendorSpecificEvent(hmd_->id(), VREvent_DriverRequestedQuit, {}, 0);
        }
      }
    }
    // A headset reported what it is: the devices follow it (it may be another headset than before, see Family).
    if (server_ && server_->headset_generation() != headset_gen_) {
      headset_gen_ = server_->headset_generation();
      const std::string model = server_->headset_model();
      if (!model.empty()) SwitchHeadset(model);
    }
    VREvent_t e;
    while (VRServerDriverHost()->PollNextEvent(&e, sizeof e)) {
      if (e.eventType == VREvent_Input_HapticVibration) {
        auto& h = e.data.hapticVibration;
        for (Controller* c : Controllers()) c->OnHaptic(h.componentHandle, h.fDurationSeconds, h.fFrequency, h.fAmplitude);
      }
    }
  }
  bool ShouldBlockStandbyMode() override { return false; }
  void EnterStandby() override {}
  void LeaveStandby() override {}

 private:
  // The controllers added so far. Never called into SteamVR under ctrl_mu_: the main thread (RunFrame) and the
  // tracking thread would wait on each other. The list only grows and its devices live until Cleanup.
  std::vector<Controller*> Controllers() {
    std::lock_guard<std::mutex> g(ctrl_mu_);
    std::vector<Controller*> v;
    for (auto& c : ctrl_) v.push_back(c.get());
    return v;
  }

  // The left and right controllers of a headset family, added to SteamVR.
  void AddControllers(Family f, const std::string& model) {
    for (int i = 0; i < 2; i++) {
      auto c = std::make_unique<Controller>(server_.get(), f, model, &family_, i);
      Controller* p = c.get();
      {
        std::lock_guard<std::mutex> g(ctrl_mu_);
        ctrl_.push_back(std::move(c));
      }
      VRServerDriverHost()->TrackedDeviceAdded(kFamilies[f].serial[i], TrackedDeviceClass_Controller, p);
    }
  }

  // The headset connected is `model`: the headset device takes its name, icons, IPD and field of view, its family's
  // controllers are connected (added the first time) and the others disconnected. Remembered for the next start.
  void SwitchHeadset(const std::string& model) {
    const Family f = FamilyOf(model);
    bool have = false;
    for (Controller* c : Controllers())
      if (!c->hand() && c->family() == f) have = true;
    if (!have) AddControllers(f, model);
    const Family before = Family(family_.exchange(f));
    for (Controller* c : Controllers())
      if (!c->hand() && c->family() == f) c->Restyle(model);
    if (hmd_) hmd_->Retarget(model);
    {   // Remembered for the next start (see "headsetFov" above).
      const newlink::Fov a = server_->fov(0), b = server_->fov(1);
      char v[160];
      std::snprintf(v, sizeof v, "%.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f", a.left, a.right, a.up, a.down, b.left,
                    b.right, b.up, b.down);
      if (StateString("headsetFov") != v) SaveState("headsetFov", v);
      const float m = server_->fov_margin();
      std::snprintf(v, sizeof v, "%.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f", a.left / m, a.right / m, a.up / m,
                    a.down / m, b.left / m, b.right / m, b.up / m, b.down / m);
      if (StateString("headsetFovRaw") != v) SaveState("headsetFovRaw", v);
    }
    if (model != model_) {
      Log("headset: " + model + (f != before ? std::string(", controllers switched from ") + kFamilyNames[before] +
                                                   " to " + kFamilyNames[f] + (have ? "" : " (added)")
                                             : std::string()));
      model_ = model;
      SaveState("headsetModel", model);
    }
  }

  void TrackingLoop() {
    uint64_t gen = ~0ull;
    int idle = 0;
    while (running_) {
      uint64_t g = server_->tracking_generation();
      if (g != gen || ++idle >= 10) {  // on each tracking update, or every 10 ms without one
        gen = g;
        idle = 0;
        if (hmd_) hmd_->UpdatePose();
        for (Controller* c : Controllers()) c->Update();
        for (auto& b : body_) b->Update();
      }
      Sleep(1);
    }
  }
  uint64_t headset_gen_ = 0;   // StreamServer::headset_generation already handled (RunFrame)
  std::string model_;          // the headset model the devices follow (RunFrame's thread)
  std::atomic<int> family_{kPico};   // its family: those controllers are connected
  std::unique_ptr<StreamServer> server_;
  std::unique_ptr<Hmd> hmd_;
  int quit_check_ = 0;   // RunFrame calls since the quit request file was last checked
  std::mutex ctrl_mu_;
  // Each family's left and right controllers added so far, and the hands (hand tracking). Only ever grows: SteamVR
  // keeps the devices until it stops.
  std::vector<std::unique_ptr<Controller>> ctrl_;
  std::vector<const BodyPoint*> body_points_;
  std::vector<std::unique_ptr<BodyTracker>> body_;
  std::thread tracker_;
  bool active_ = false;   // this SteamVR is NewLink's (ShouldActivate); otherwise nothing was added or started
  std::atomic<bool> running_{false};
};

Provider g_provider;

}  // namespace

extern "C" __declspec(dllexport) void* HmdDriverFactory(const char* name, int* code) {
  if (!std::strcmp(name, IServerTrackedDeviceProvider_Version)) return &g_provider;
  if (code) *code = VRInitError_Init_InterfaceNotFound;
  return nullptr;
}
