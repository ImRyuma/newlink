#include "xr_vendor.h"

#include <dlfcn.h>
#include <openxr/openxr_loader_negotiation.h>

#include <cstring>

#include "shared.h"

namespace nlv {

namespace {

PFN_xrGetInstanceProcAddr g_pico_gpa = nullptr;   // PICO runtime's own, kept by MarkPicoApiClass

// Extensions NewLink knows: the capability bit each gives the PC app, and the support flag set when NewLink enables
// it (null: listed for the PC app only, enabled elsewhere if at all, e.g. by body_face.cpp).
struct KnownExtension {
  const char* name;
  uint64_t feature;
  bool XrSupport::*flag;
};

const KnownExtension kExtensions[] = {
    // Standard (EXT / KHR)
    {"XR_EXT_hand_tracking", nlc::kFeatHandTracking, nullptr},
    {"XR_EXT_eye_gaze_interaction", nlc::kFeatEyeGaze, nullptr},
    {"XR_EXT_performance_settings", nlc::kFeatPerformanceSettings, &XrSupport::perf_settings},
    // PICO (BD / PICO)
    {"XR_BD_controller_interaction", nlc::kFeatBdController, &XrSupport::bd_controller},
    {kPicoLayerSettingsExtension, nlc::kFeatPicoLayerSettings, &XrSupport::pico_layer_settings},
    // Meta (FB / META)
    {"XR_FB_display_refresh_rate", nlc::kFeatRefreshRate, &XrSupport::refresh_rate},
    {"XR_FB_composition_layer_settings", nlc::kFeatFbLayerSettings, &XrSupport::fb_layer_settings},
    {"XR_FB_face_tracking2", nlc::kFeatFaceTrackingFb, nullptr},
    {"XR_FB_body_tracking", nlc::kFeatBodyTrackingFb, nullptr},
    {"XR_FB_passthrough", nlc::kFeatPassthroughFb, nullptr},
    {"XR_FB_foveation", nlc::kFeatFoveationFb, nullptr},
    {"XR_FB_color_space", nlc::kFeatColorSpaceFb, &XrSupport::color_space},
    {"XR_META_local_dimming", nlc::kFeatLocalDimming, &XrSupport::local_dimming},
    {"XR_META_touch_controller_plus", nlc::kFeatTouchPlus, &XrSupport::touch_plus},
    {"XR_FB_touch_controller_pro", 0, &XrSupport::touch_pro},
    // HTC
    {"XR_HTC_facial_tracking", nlc::kFeatFaceTrackingHtc, nullptr},
    {"XR_HTC_vive_focus3_controller_interaction", 0, &XrSupport::focus3_controller},
};

}  // namespace

// The PICO runtime lists its own extensions (XR_PICO_layer_settings among them) only once the app has announced
// which API classes it uses, through a runtime function the PICO OpenXR loader calls right after loading the runtime:
// xrMarkApiClass(0x3b). The Khronos loader does not know it, so it is reached here through the runtime's own
// xrGetInstanceProcAddr, obtained from the PICO forward loader that the Khronos loader has already opened in this
// process (/vendor/etc/openxr/1/active_runtime.json). It must run before the Khronos loader loads the runtime (its
// first extension enumeration), since the loader keeps the extension list it gets then and refuses any other at
// xrCreateInstance: so the forward loader is opened and initialised here first (the Khronos loader later opens the
// same instance again).
bool MarkPicoApiClass(const XrLoaderInitInfoAndroidKHR& init) {
  struct LoaderInfo {
    XrLoaderInterfaceStructs type; uint32_t version; size_t size;
    uint32_t min_interface, max_interface; XrVersion min_api, max_api;
  };
  struct RuntimeRequest {
    XrLoaderInterfaceStructs type; uint32_t version; size_t size;
    uint32_t interface_version; XrVersion api_version; PFN_xrGetInstanceProcAddr get_proc_addr;
  };
  using Negotiate = XrResult (*)(const LoaderInfo*, RuntimeRequest*);
  using MarkApiClass = XrResult (*)(uint64_t);
  void* lib = dlopen("libopenxr_forwardloader.so", RTLD_NOW);   // kept open: the Khronos loader uses it next
  if (!lib) return false;   // not the PICO runtime
  auto initialize = reinterpret_cast<PFN_xrInitializeLoaderKHR>(dlsym(lib, "xrInitializeLoaderKHR"));
  auto negotiate = reinterpret_cast<Negotiate>(dlsym(lib, "xrNegotiateLoaderRuntimeInterface"));
  bool ok = false;
  if (initialize && negotiate &&
      XR_SUCCEEDED(initialize(reinterpret_cast<const XrLoaderInitInfoBaseHeaderKHR*>(&init)))) {
    LoaderInfo li{XR_LOADER_INTERFACE_STRUCT_LOADER_INFO, 1, sizeof(LoaderInfo), 1, 1, XR_MAKE_VERSION(1, 0, 0),
                  XR_MAKE_VERSION(1, 0x3ff, 0xfff)};
    RuntimeRequest rr{XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST, 1, sizeof(RuntimeRequest), 0, 0, nullptr};
    MarkApiClass mark = nullptr;
    if (XR_SUCCEEDED(negotiate(&li, &rr)) && rr.get_proc_addr && (g_pico_gpa = rr.get_proc_addr) &&
        XR_SUCCEEDED(rr.get_proc_addr(XR_NULL_HANDLE, "xrMarkApiClass", reinterpret_cast<PFN_xrVoidFunction*>(&mark))) &&
        mark)
      ok = XR_SUCCEEDED(mark(0x3b));
  }
  return ok;
}

PFN_xrGetInstanceProcAddr PicoRuntimeGetProcAddr() { return g_pico_gpa; }

XrSupport PickExtensions(const std::vector<XrExtensionProperties>& exts, std::vector<const char*>* enable) {
  XrSupport s;
  for (auto& e : exts)
    for (auto& k : kExtensions) {
      if (std::strcmp(e.extensionName, k.name)) continue;
      s.features |= k.feature;
      if (k.flag && !(s.*k.flag)) {
        s.*k.flag = true;
        enable->push_back(k.name);
      }
    }
  return s;
}

std::vector<ControllerProfile> ControllerProfiles(const XrSupport& s) {
  std::vector<ControllerProfile> p;
  if (s.bd_controller) p.push_back({"/interaction_profiles/bytedance/pico4_controller", true});
  if (s.touch_plus) p.push_back({"/interaction_profiles/meta/touch_controller_plus", false});
  if (s.touch_pro) p.push_back({"/interaction_profiles/facebook/touch_controller_pro", false});
  if (s.focus3_controller) p.push_back({"/interaction_profiles/htc/vive_focus3_controller", false});
  p.push_back({"/interaction_profiles/oculus/touch_controller", false});
  return p;
}

}  // namespace nlv
