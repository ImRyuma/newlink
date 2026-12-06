// What the NewLink headset app's two activities share. The app is a floating window in the PICO home
// (android.app.NativeActivity, window_app.cpp: PC list, home screen, the PC's desktop) and an immersive activity for
// the SteamVR stream (StreamActivity, main.cpp). Both run in one process and share its control channel.
#pragma once
#include <android_native_app_glue.h>

#include <string>

#include "control.h"
#include "../../src/nl_protocol.h"

// Headset app version, sent in the capabilities: keep in step with AndroidManifest.xml.
constexpr const char* kAppVersionName = "0.1.49";
constexpr uint16_t kAppVersionCode = 45;
// Codecs the decoder takes (bit 1 << nlp::Codec).
constexpr uint32_t kDecoderCodecs = (1u << nlp::kH264) | (1u << nlp::kHevc);
// What this app does with the NewLink stream (Capabilities::features, high bits).
constexpr uint64_t kAppFeatures = nlc::kFeatEdgeWarp | nlc::kFeatColorModes | nlc::kFeatAudioOut |
                                  nlc::kFeatMicrophone | nlc::kFeatSharpen | nlc::kFeatSaturation;

// The control channel (PC list, connection to the chosen PC, launch requests), started once for the process.
Control& SharedControl();
void StartSharedControl(const std::string& files_dir, const std::string& headset_name);

// Capabilities: the immersive activity reads the OpenXR ones and keeps them in the app's files, so that the window,
// which has no OpenXR session, can send them too. Basic: what is known without OpenXR.
void BasicCapabilities(nlc::Capabilities* c);
bool LoadCapabilities(const std::string& files_dir, nlc::Capabilities* c);
void SaveCapabilities(const std::string& files_dir, const nlc::Capabilities& c);

// The window's entry point (android_main calls it for the floating window).
void RunWindowApp(android_app* app);
