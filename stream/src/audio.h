// PC audio to the headset and headset microphone to the PC, through WASAPI (shared mode).
// - Capture: loopback of one or more render devices (see AudioCapture), converted to 48 kHz 16-bit stereo and
//   delivered in 10 ms blocks.
// - Playback: 48 kHz 16-bit stereo blocks played on a render device chosen by name, e.g. the input side of a virtual
//   audio cable, so that apps can use the headset microphone as their input.
#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace newlink {

std::vector<std::string> ListRenderDevices();

// Volume: 16-bit samples scaled by percent (100: unchanged, 0: silence, above 100: louder), clipped at full scale.
inline void ScaleVolume(const int16_t* in, int16_t* out, size_t samples, int percent) {
  if (percent < 0) percent = 0;
  for (size_t i = 0; i < samples; i++) {
    const int32_t v = int32_t(in[i]) * percent / 100;
    out[i] = int16_t(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
  }
}

// Input side of a virtual audio cable for the headset microphone: VB-Audio Virtual Cable ("CABLE Input") or
// Virtual Audio Cable ("Line 1"). Empty if none is installed.
std::string FindVirtualCable();

// 48 kHz stereo from one output's loopback packets: any channel layout mixed down to stereo (centre and surrounds at
// -3 dB, LFE left out), any rate converted by linear interpolation. Input: interleaved float frames.
class StereoResampler {
 public:
  void Configure(uint32_t rate, int channels, uint32_t channel_mask);
  void Process(const float* in, size_t frames, std::vector<float>* out);  // appends stereo frames
  void Reset() { pos_ = 0; last_l_ = last_r_ = 0; }

 private:
  double step_ = 1;  // input frames per output frame
  int channels_ = 2;
  std::vector<float> gain_l_, gain_r_;
  double pos_ = 0;   // next output position, in input frames from the start of the next packet (-1: last frame)
  float last_l_ = 0, last_r_ = 0;
};

// 48 kHz stereo frames between a capture thread and the 10 ms mixer clock. Reading starts once 20 ms are queued; the
// queue is kept near that by reading one frame more or less per block (0.2 %, inaudible) as the two clocks drift.
class DriftBuffer {
 public:
  void Push(const float* stereo, size_t frames);
  bool MixInto(float* mix, size_t frames);  // adds `frames` frames to mix; false (nothing added) while short
  size_t level();

 private:
  std::mutex mu_;
  std::vector<float> q_;
  bool primed_ = false;
};

// PC sound for the headset, as 10 ms blocks of 48 kHz stereo sent at a steady pace (silence included). `source`:
//   ""     automatic: every hardware output a program plays on, so the final mix of a software mixer (SteelSeries
//          Sonar, Voicemeeter...) on the real headphones or speakers, and a streaming app's virtual speakers
//          (Virtual Desktop, Steam Link...) a program plays on; the default output when none plays;
//   names  outputs separated by '|' (a full name, or part of one), mixed together.
class AudioCapture {
 public:
  using BlockFn = std::function<void(const int16_t* pcm, size_t frames)>;  // 480 frames, stereo
  using SourcesFn = std::function<void(const std::vector<std::string>& names)>;
  AudioCapture();
  ~AudioCapture();
  bool Start(const std::string& source, BlockFn fn, std::function<void(const std::string&)> log,
             SourcesFn on_sources = nullptr);
  void SetSource(const std::string& source);  // while running
  void Stop();
  struct Device;

 private:
  void Run();
  void Choose(void* enumerator, const std::string& source, bool force);
  std::mutex source_mu_;
  std::string source_;
  BlockFn fn_;
  SourcesFn on_sources_;
  std::function<void(const std::string&)> log_;
  std::atomic<bool> running_{false};
  std::atomic<bool> changed_{false};  // set by device notifications and SetSource: choose again now
  std::thread th_;
  std::vector<std::unique_ptr<Device>> devices_;
  std::string chosen_;                // names last reported
};

class AudioPlayback {
 public:
  ~AudioPlayback() { Stop(); }
  // device_match: part of the output's name; "*" the default output (newlink_receiver). Empty: plays nothing.
  bool Start(const std::string& device_match, std::function<void(const std::string&)> log);
  void Stop();
  void Push(const int16_t* pcm, size_t frames);  // 48 kHz stereo

 private:
  void Run();
  std::string match_;
  std::function<void(const std::string&)> log_;
  std::atomic<bool> running_{false};
  std::thread th_;
  std::mutex mu_;
  std::vector<int16_t> queue_;
};

}  // namespace newlink
