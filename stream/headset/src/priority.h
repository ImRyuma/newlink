// Thread priority for the streaming path. When the headset's tracking works harder (a bare wall, few features), its
// services take more CPU; at the default priority the threads that receive and decode the video were then delayed by
// 100 ms and more. Android lets an app raise its own threads up to the audio priorities.
#pragma once
#include <android/log.h>
#include <sys/resource.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

inline void RaiseThreadPriority(const char* name, int nice_value = -19) {
  int r = setpriority(PRIO_PROCESS, gettid(), nice_value);
  __android_log_print(ANDROID_LOG_INFO, "NewLink", "thread %s: priority %d %s", name, nice_value,
                      r == 0 ? "set" : std::strerror(errno));
}
