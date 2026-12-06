// Vendor-specific OpenXR support, kept apart from the frame loop: which runtime extensions NewLink uses, the
// capability bits they give, and the controller interaction profiles it suggests bindings for.
//
// One APK runs on every headset: everything here is optional and checked against what the runtime lists. To support
// a new headset, add its extensions to kExtensions and its controller profile to ControllerProfiles() (see
// docs/adding-a-headset.md).
#pragma once

#include <EGL/egl.h>
#include <jni.h>

#ifndef XR_USE_PLATFORM_ANDROID
#define XR_USE_PLATFORM_ANDROID
#endif
#ifndef XR_USE_GRAPHICS_API_OPENGL_ES
#define XR_USE_GRAPHICS_API_OPENGL_ES
#endif
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <cstdint>
#include <vector>

namespace nlv {

// XR_PICO_layer_settings, a PICO runtime extension missing from the Khronos headers (values from PICO's public OpenXR
// SDK headers): chained to a composition layer, it asks the compositor for its super resolution or sharpening.
constexpr const char* kPicoLayerSettingsExtension = "XR_PICO_layer_settings";
constexpr XrStructureType kTypeLayerSettingsPico = XrStructureType(1010004000);
constexpr XrFlags64 kLayerSettingsSuperResolutionPico = 0x40;         // Snapdragon Game Super Resolution
constexpr XrFlags64 kLayerSettingsNeuralSuperResolutionPico = 0x80;   // PICO's neural variant (NGSR)
struct XrLayerSettingsPico {
  XrStructureType type;
  const void* next;
  XrFlags64 layerFlags;
};

// Announces NewLink's API classes to the PICO runtime before the Khronos loader loads it, so that the runtime lists
// its own extensions. Returns false, harmlessly, on other runtimes.
bool MarkPicoApiClass(const XrLoaderInitInfoAndroidKHR& init);
// The PICO runtime's own xrGetInstanceProcAddr, found by MarkPicoApiClass (null on other runtimes).
PFN_xrGetInstanceProcAddr PicoRuntimeGetProcAddr();

// What the runtime offers among the extensions NewLink knows.
struct XrSupport {
  uint64_t features = 0;              // nlc::kFeat* bits from the listed extensions
  bool bd_controller = false;         // XR_BD_controller_interaction: PICO 4 / 4 Ultra controllers
  bool touch_plus = false;            // XR_META_touch_controller_plus: Quest 3 / 3S controllers
  bool touch_pro = false;             // XR_FB_touch_controller_pro: Quest Pro controllers
  bool focus3_controller = false;     // XR_HTC_vive_focus3_controller_interaction: VIVE Focus 3 / XR Elite
  bool fb_layer_settings = false;     // XR_FB_composition_layer_settings: runtime super-sampling and sharpening
  bool pico_layer_settings = false;   // XR_PICO_layer_settings: PICO's super resolution
  bool perf_settings = false;         // XR_EXT_performance_settings
  bool refresh_rate = false;          // XR_FB_display_refresh_rate
  bool local_dimming = false;         // XR_META_local_dimming: Quest Pro's mini-LED backlight zones
  bool color_space = false;           // XR_FB_color_space
};

// Reads the runtime's extension list: fills the support flags and appends the extensions to enable.
XrSupport PickExtensions(const std::vector<XrExtensionProperties>& exts, std::vector<const char*>* enable);

// A controller interaction profile to suggest bindings for. Every profile here has the same inputs (grip and aim
// poses, trigger, squeeze, thumbstick, A/B/X/Y); menu_right says whether the right controller has a menu button that
// apps may bind (on most, the right one is the reserved system button).
struct ControllerProfile {
  const char* path;
  bool menu_right;
};

// The profiles the runtime can use, most specific first. The Oculus Touch profile is always included: most runtimes
// map their own controllers to it.
std::vector<ControllerProfile> ControllerProfiles(const XrSupport& support);

}  // namespace nlv
