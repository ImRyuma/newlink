#include "telemetry.h"

#include <android/log.h>

#include <chrono>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "NewLink", __VA_ARGS__)

namespace {

// Clears a pending Java exception; true when there was one (the call failed).
bool Failed(JNIEnv* env) {
  if (!env->ExceptionCheck()) return false;
  env->ExceptionClear();
  return true;
}

int CallInt(JNIEnv* env, jobject o, const char* name, int fallback) {
  if (!o) return fallback;
  jclass c = env->GetObjectClass(o);
  jmethodID m = env->GetMethodID(c, name, "()I");
  env->DeleteLocalRef(c);
  if (Failed(env) || !m) return fallback;
  int v = env->CallIntMethod(o, m);
  return Failed(env) ? fallback : v;
}

jobject SystemService(JNIEnv* env, jobject context, const char* name) {
  jclass c = env->GetObjectClass(context);
  jmethodID m = env->GetMethodID(c, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;");
  env->DeleteLocalRef(c);
  if (Failed(env) || !m) return nullptr;
  jstring s = env->NewStringUTF(name);
  jobject o = env->CallObjectMethod(context, m, s);
  env->DeleteLocalRef(s);
  return Failed(env) ? nullptr : o;
}

}  // namespace

void DeviceTelemetry::Start(JavaVM* vm, jobject activity) {
  if (run_ || !vm || !activity) return;
  vm_ = vm;
  JNIEnv* env = nullptr;
  bool attached = false;
  if (vm_->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) {
    if (vm_->AttachCurrentThread(&env, nullptr) != JNI_OK) return;
    attached = true;
  }
  activity_ = env->NewGlobalRef(activity);
  if (attached) vm_->DetachCurrentThread();
  run_ = true;
  thread_ = std::thread(&DeviceTelemetry::Loop, this);
}

void DeviceTelemetry::Stop() {
  run_ = false;
  if (thread_.joinable()) thread_.join();
}

DeviceState DeviceTelemetry::Get() {
  std::lock_guard<std::mutex> g(mu_);
  return state_;
}

void DeviceTelemetry::Loop() {
  JNIEnv* env = nullptr;
  if (vm_->AttachCurrentThread(&env, nullptr) != JNI_OK) return;
  bool logged = false;
  while (run_) {
    DeviceState s;
    Read(env, s);
    {
      std::lock_guard<std::mutex> g(mu_);
      state_ = s;
    }
    if (!logged) {
      logged = true;
      LOGI("device state: battery %d%%%s, thermal status %d, Wi-Fi %d MHz %d dBm %d/%d Mb/s", s.battery_pct,
           s.charging == 1 ? " (charging)" : "", s.thermal_status, s.wifi_mhz, s.wifi_rssi_dbm, s.wifi_tx_mbps,
           s.wifi_rx_mbps);
    }
    for (int i = 0; i < 20 && run_; i++) std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  env->DeleteGlobalRef(activity_);
  activity_ = nullptr;
  vm_->DetachCurrentThread();
}

void DeviceTelemetry::Read(JNIEnv* env, DeviceState& s) {
  env->PushLocalFrame(32);
  // Battery: the sticky ACTION_BATTERY_CHANGED broadcast, read without registering a receiver.
  jclass filterCls = env->FindClass("android/content/IntentFilter");
  jmethodID filterNew = filterCls ? env->GetMethodID(filterCls, "<init>", "(Ljava/lang/String;)V") : nullptr;
  if (!Failed(env) && filterNew) {
    jstring action = env->NewStringUTF("android.intent.action.BATTERY_CHANGED");
    jobject filter = env->NewObject(filterCls, filterNew, action);
    jclass actCls = env->GetObjectClass(activity_);
    jmethodID reg = env->GetMethodID(actCls, "registerReceiver",
                                     "(Landroid/content/BroadcastReceiver;Landroid/content/IntentFilter;)Landroid/content/Intent;");
    jobject intent = !Failed(env) && reg && filter ? env->CallObjectMethod(activity_, reg, nullptr, filter) : nullptr;
    if (!Failed(env) && intent) {
      jclass intentCls = env->GetObjectClass(intent);
      jmethodID getInt = env->GetMethodID(intentCls, "getIntExtra", "(Ljava/lang/String;I)I");
      auto extra = [&](const char* key, int fallback) {
        jstring k = env->NewStringUTF(key);
        int v = env->CallIntMethod(intent, getInt, k, fallback);
        env->DeleteLocalRef(k);
        return Failed(env) ? fallback : v;
      };
      if (!Failed(env) && getInt) {
        int level = extra("level", -1), scale = extra("scale", -1);
        if (level >= 0 && scale > 0) s.battery_pct = level * 100 / scale;
        s.charging = extra("plugged", 0) != 0 ? 1 : 0;
        s.battery_temp_dc = extra("temperature", -1);
      }
    }
  }
  Failed(env);
  // Thermal status (Android 10+).
  jobject power = SystemService(env, activity_, "power");
  s.thermal_status = CallInt(env, power, "getCurrentThermalStatus", -1);
  // Wi-Fi link: signal, frequency and link speeds need only ACCESS_WIFI_STATE (no location permission).
  jobject wifi = SystemService(env, activity_, "wifi");
  if (wifi) {
    jclass wc = env->GetObjectClass(wifi);
    jmethodID info = env->GetMethodID(wc, "getConnectionInfo", "()Landroid/net/wifi/WifiInfo;");
    jobject wi = !Failed(env) && info ? env->CallObjectMethod(wifi, info) : nullptr;
    if (!Failed(env) && wi) {
      int rssi = CallInt(env, wi, "getRssi", 0);
      int mhz = CallInt(env, wi, "getFrequency", 0);
      if (mhz > 0 && rssi > -127 && rssi < 0) {
        s.wifi_mhz = mhz;
        s.wifi_rssi_dbm = rssi;
        s.wifi_tx_mbps = CallInt(env, wi, "getTxLinkSpeedMbps", 0);
        s.wifi_rx_mbps = CallInt(env, wi, "getRxLinkSpeedMbps", 0);
        if (s.wifi_tx_mbps <= 0) s.wifi_tx_mbps = CallInt(env, wi, "getLinkSpeed", 0);
        if (s.wifi_rx_mbps < 0) s.wifi_rx_mbps = 0;
      }
    }
  }
  Failed(env);
  env->PopLocalFrame(nullptr);
}
