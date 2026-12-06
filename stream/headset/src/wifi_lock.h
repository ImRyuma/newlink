// Wi-Fi lock held while a PC streams to the headset.
//
// Android saves power on Wi-Fi between packets and scans for other networks now and then; each costs tens of
// milliseconds during which no video arrives, seen as stutter. WifiManager's low-latency lock (Android 10+, standard
// API, any brand) turns both off while the app is in front with the screen on, and Android drops it by itself
// otherwise. It needs android.permission.WAKE_LOCK, a normal permission granted at install.
#pragma once
#include <android/log.h>
#include <jni.h>

namespace nlw {

class WifiLock {
 public:
  // Takes the lock (on) or gives it back. Cheap when nothing changes: call it every frame. Render thread only.
  void Hold(JNIEnv* env, jobject activity, bool on) {
    if (!env || !activity || on == (lock_ != nullptr) || failed_) return;
    if (on) Acquire(env, activity);
    else Release(env);
  }
  void Release(JNIEnv* env) {
    if (!lock_ || !env) return;
    jclass c = env->GetObjectClass(lock_);
    jmethodID release = c ? env->GetMethodID(c, "release", "()V") : nullptr;
    if (release) env->CallVoidMethod(lock_, release);
    if (env->ExceptionCheck()) env->ExceptionClear();
    if (c) env->DeleteLocalRef(c);
    env->DeleteGlobalRef(lock_);
    lock_ = nullptr;
    __android_log_print(ANDROID_LOG_INFO, "NewLink", "wifi: low-latency lock released");
  }

 private:
  static constexpr int kWifiModeFullLowLatency = 4;   // WifiManager.WIFI_MODE_FULL_LOW_LATENCY (API 29)

  void Acquire(JNIEnv* env, jobject activity) {
    env->PushLocalFrame(16);
    jobject lock = nullptr;
    jclass ac = env->GetObjectClass(activity);
    jmethodID gss = env->GetMethodID(ac, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;");
    jobject wifi = gss ? env->CallObjectMethod(activity, gss, env->NewStringUTF("wifi")) : nullptr;
    if (!env->ExceptionCheck() && wifi) {
      jclass wc = env->GetObjectClass(wifi);
      jmethodID create = env->GetMethodID(wc, "createWifiLock", "(ILjava/lang/String;)Landroid/net/wifi/WifiManager$WifiLock;");
      if (!env->ExceptionCheck() && create)
        lock = env->CallObjectMethod(wifi, create, kWifiModeFullLowLatency, env->NewStringUTF("NewLink stream"));
      if (!env->ExceptionCheck() && lock) {
        jclass lc = env->GetObjectClass(lock);
        jmethodID counted = env->GetMethodID(lc, "setReferenceCounted", "(Z)V");
        jmethodID acquire = env->GetMethodID(lc, "acquire", "()V");
        if (counted) env->CallVoidMethod(lock, counted, JNI_FALSE);
        if (!env->ExceptionCheck() && acquire) env->CallVoidMethod(lock, acquire);
        if (!env->ExceptionCheck()) lock_ = env->NewGlobalRef(lock);
      }
    }
    if (env->ExceptionCheck()) {
      env->ExceptionClear();
      failed_ = true;   // e.g. the permission missing: not retried every frame
      __android_log_print(ANDROID_LOG_WARN, "NewLink", "wifi: low-latency lock unavailable");
    } else if (lock_) {
      __android_log_print(ANDROID_LOG_INFO, "NewLink", "wifi: low-latency lock held while streaming");
    }
    env->PopLocalFrame(nullptr);
  }

  jobject lock_ = nullptr;
  bool failed_ = false;
};

}  // namespace nlw
