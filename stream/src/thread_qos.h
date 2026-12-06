// Scheduling of the streaming threads that run inside SteamVR's server (vrserver.exe).
//
// Windows 11 runs the threads of a process that has no window in front at reduced speed to save power (EcoQoS,
// "power throttling"), mostly on the efficiency cores of hybrid CPUs. vrserver.exe never has a window in front, so the
// vsync and encoder threads could be slowed in the middle of a frame. Each of these threads opts itself out; the rest
// of vrserver.exe (other drivers' threads) is left as Windows decides.
#pragma once
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace newlink {

// Sets the calling thread's priority, names it (shown by debuggers and in ETW traces) and asks Windows not to throttle
// it. Failures are ignored: older Windows versions lack the power throttling or naming calls.
inline void SetStreamingThread(int priority, const wchar_t* name) {
#ifdef _WIN32
  SetThreadPriority(GetCurrentThread(), priority);
  THREAD_POWER_THROTTLING_STATE s{};
  s.Version = THREAD_POWER_THROTTLING_CURRENT_VERSION;
  s.ControlMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
  s.StateMask = 0;   // controlled, and not throttled
  SetThreadInformation(GetCurrentThread(), ThreadPowerThrottling, &s, sizeof s);
  using SetDescription = HRESULT(WINAPI*)(HANDLE, PCWSTR);
  if (HMODULE k = GetModuleHandleW(L"kernel32.dll"))
    if (auto set = reinterpret_cast<SetDescription>(GetProcAddress(k, "SetThreadDescription"))) set(GetCurrentThread(), name);
#else
  (void)priority;
  (void)name;
#endif
}

}  // namespace newlink
