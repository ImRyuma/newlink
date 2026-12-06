// The headset's battery, thermal state and Wi-Fi link, read every 2 seconds on a thread of its own through the
// standard Android APIs (no root, no adb, no developer mode). The values go to the PC app with the stream statistics
// (nlc::Telemetry), so NewLink and the VR Performance Logger see them on every brand of headset.
#pragma once
#include <jni.h>

#include <atomic>
#include <mutex>
#include <thread>

struct DeviceState {
  int battery_pct = -1;       // 0..100
  int charging = -1;          // 0 / 1
  int battery_temp_dc = -1;   // tenths of a degree C
  int thermal_status = -1;    // PowerManager.THERMAL_STATUS_*
  int wifi_mhz = 0, wifi_rssi_dbm = 0, wifi_tx_mbps = 0, wifi_rx_mbps = 0;
};

class DeviceTelemetry {
 public:
  ~DeviceTelemetry() { Stop(); }
  // activity: the NativeActivity's object (a global reference is taken).
  void Start(JavaVM* vm, jobject activity);
  void Stop();
  DeviceState Get();

 private:
  void Loop();
  void Read(JNIEnv* env, DeviceState& s);

  JavaVM* vm_ = nullptr;
  jobject activity_ = nullptr;   // global reference, owned by the thread
  std::mutex mu_;
  DeviceState state_;
  std::atomic<bool> run_{false};
  std::thread thread_;
};
