// Headset audio with AAudio (low-latency mode): plays the PC's sound from a small jitter buffer, and records the
// microphone in 10 ms blocks for the PC.
#pragma once
#include <aaudio/AAudio.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

class AudioOut {
 public:
  ~AudioOut() { Stop(); }
  bool Start();
  void Stop();
  // Network thread: one block of 48 kHz stereo PCM.
  void Push(const int16_t* pcm, size_t frames);
  std::atomic<uint32_t> underruns{0}, dropped_frames{0};
  std::atomic<int> peak{0};   // largest sample received since the last report (0: silence from the PC)
  std::atomic<int> volume{100};   // percent applied to the PC's sound (the menu's "PC sound")
  int buffered_ms();

 private:
  static aaudio_data_callback_result_t OnData(AAudioStream*, void* user, void* data, int32_t frames);
  static void OnError(AAudioStream*, void* user, aaudio_result_t error);
  AAudioStream* stream_ = nullptr;
  std::mutex mu_;
  std::vector<int16_t> ring_;   // interleaved stereo
  size_t read_ = 0, size_ = 0;  // in frames
  bool playing_ = false;        // false while refilling after an underrun
  std::atomic<bool> restart_{false};
};

class Microphone {
 public:
  using BlockFn = std::function<void(const int16_t* pcm, size_t frames)>;  // 480 frames, mono
  ~Microphone() { Stop(); }
  // voice: echo cancellation and noise suppression; otherwise echo cancellation only (the PICO 4 cancels the echo of
  // its speakers in hardware for both).
  bool Start(BlockFn fn, bool voice);
  void Stop();
  bool running() const { return stream_ != nullptr; }

 private:
  static aaudio_data_callback_result_t OnData(AAudioStream*, void* user, void* data, int32_t frames);
  void SendLoop();
  AAudioStream* stream_ = nullptr;
  BlockFn fn_;
  std::vector<int16_t> block_;
  std::mutex mu_;
  std::condition_variable cv_;
  std::deque<std::vector<int16_t>> queue_;  // blocks waiting for the sender thread (the callback must not block)
  std::thread sender_;
  std::atomic<bool> run_{false};
};
