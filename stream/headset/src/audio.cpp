#include "audio.h"

#include <android/log.h>
#include <sys/system_properties.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>

#include "../../src/nl_protocol.h"

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "NewLink", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "NewLink", __VA_ARGS__)

namespace {
// Jitter buffer: start (or restart after an underrun) once kStartMs are buffered; above kMaxMs, the oldest audio is
// dropped back to kStartMs (keeps the delay bounded when the PC's clock runs slightly faster than the headset's).
constexpr int kStartMs = 30, kMaxMs = 90;
constexpr size_t kRingFrames = nlp::kAudioRate / 2;  // 500 ms
constexpr size_t Ms(int ms) { return size_t(nlp::kAudioRate) * size_t(ms) / 1000; }
}  // namespace

bool AudioOut::Start() {
  Stop();
  {
    std::lock_guard<std::mutex> l(mu_);
    ring_.assign(kRingFrames * 2, 0);
    read_ = size_ = 0;
    playing_ = false;
  }
  AAudioStreamBuilder* b = nullptr;
  if (AAudio_createStreamBuilder(&b) != AAUDIO_OK) return false;
  AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_OUTPUT);
  AAudioStreamBuilder_setSampleRate(b, nlp::kAudioRate);
  AAudioStreamBuilder_setChannelCount(b, 2);
  AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
  AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
  AAudioStreamBuilder_setUsage(b, AAUDIO_USAGE_GAME);
  AAudioStreamBuilder_setContentType(b, AAUDIO_CONTENT_TYPE_MUSIC);
  AAudioStreamBuilder_setDataCallback(b, &AudioOut::OnData, this);
  AAudioStreamBuilder_setErrorCallback(b, &AudioOut::OnError, this);
  aaudio_result_t r = AAudioStreamBuilder_openStream(b, &stream_);
  AAudioStreamBuilder_delete(b);
  if (r != AAUDIO_OK) {
    LOGE("audio output: %s", AAudio_convertResultToText(r));
    stream_ = nullptr;
    return false;
  }
  AAudioStream_requestStart(stream_);
  LOGI("audio output: %d Hz, burst %d frames, %s", AAudioStream_getSampleRate(stream_),
       AAudioStream_getFramesPerBurst(stream_),
       AAudioStream_getPerformanceMode(stream_) == AAUDIO_PERFORMANCE_MODE_LOW_LATENCY ? "low latency" : "normal");
  return true;
}

void AudioOut::Stop() {
  if (stream_) {
    AAudioStream_requestStop(stream_);
    AAudioStream_close(stream_);
    stream_ = nullptr;
  }
}

int AudioOut::buffered_ms() {
  std::lock_guard<std::mutex> l(mu_);
  return int(size_ * 1000 / nlp::kAudioRate);
}

void AudioOut::Push(const int16_t* pcm, size_t frames) {
  if (restart_.exchange(false)) Start();  // the output device went away (e.g. headphones): reopen
  std::lock_guard<std::mutex> l(mu_);
  if (ring_.empty()) return;
  if (size_ + frames > Ms(kMaxMs)) {
    size_t drop = size_ + frames - Ms(kStartMs);
    drop = std::min(drop, size_);
    read_ = (read_ + drop) % kRingFrames;
    size_ -= drop;
    dropped_frames += uint32_t(drop);
  }
  size_t w = (read_ + size_) % kRingFrames;
  int top = peak.load(std::memory_order_relaxed);
  for (size_t i = 0; i < frames * 2; i++) top = std::max(top, std::abs(int(pcm[i])));
  peak.store(top, std::memory_order_relaxed);
  for (size_t i = 0; i < frames; i++) {
    ring_[w * 2] = pcm[i * 2];
    ring_[w * 2 + 1] = pcm[i * 2 + 1];
    w = (w + 1) % kRingFrames;
  }
  size_ += frames;
}

aaudio_data_callback_result_t AudioOut::OnData(AAudioStream*, void* user, void* data, int32_t frames) {
  auto* self = static_cast<AudioOut*>(user);
  int16_t* out = static_cast<int16_t*>(data);
  std::unique_lock<std::mutex> l(self->mu_, std::try_to_lock);  // never wait in the audio callback
  if (!l.owns_lock() || self->ring_.empty()) {
    std::memset(out, 0, size_t(frames) * 4);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
  }
  if (!self->playing_ && self->size_ >= Ms(kStartMs)) self->playing_ = true;
  size_t n = self->playing_ ? std::min(size_t(frames), self->size_) : 0;
  // Volume as a fixed-point gain (1 << 15 is 100 %), squared so that the steps sound even.
  const int pct = std::max(0, std::min(100, self->volume.load()));
  const int32_t gain = int32_t(pct * pct * 32768 / 10000);
  for (size_t i = 0; i < n; i++) {
    out[i * 2] = int16_t((int32_t(self->ring_[self->read_ * 2]) * gain) >> 15);
    out[i * 2 + 1] = int16_t((int32_t(self->ring_[self->read_ * 2 + 1]) * gain) >> 15);
    self->read_ = (self->read_ + 1) % kRingFrames;
  }
  self->size_ -= n;
  if (n < size_t(frames)) {
    std::memset(out + n * 2, 0, (size_t(frames) - n) * 4);
    if (self->playing_) {
      self->underruns++;
      self->playing_ = false;  // refill before playing again, instead of crackling
    }
  }
  return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void AudioOut::OnError(AAudioStream*, void* user, aaudio_result_t error) {
  LOGE("audio output error: %s", AAudio_convertResultToText(error));
  static_cast<AudioOut*>(user)->restart_ = true;
}

bool Microphone::Start(BlockFn fn, bool voice) {
  Stop();
  fn_ = std::move(fn);
  AAudioStreamBuilder* b = nullptr;
  if (AAudio_createStreamBuilder(&b) != AAUDIO_OK) return false;
  AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_INPUT);
  AAudioStreamBuilder_setSampleRate(b, nlp::kAudioRate);
  AAudioStreamBuilder_setChannelCount(b, 1);
  AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
  AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
  // Measured on the PICO 4 with its speakers at full volume: the voice communication, voice recognition and generic
  // presets remove the speakers' echo completely (the audio DSP's echo canceller); camcorder and voice performance keep
  // it (26 dB above silence), unprocessed partly (7.5 dB). Voice communication also gets the noise suppressor of
  // vendor/etc/audio_effects.xml. The debug.newlink.mic_preset property overrides the preset for tests.
  aaudio_input_preset_t preset = voice ? AAUDIO_INPUT_PRESET_VOICE_COMMUNICATION : AAUDIO_INPUT_PRESET_VOICE_RECOGNITION;
  char prop[PROP_VALUE_MAX] = {};
  if (__system_property_get("debug.newlink.mic_preset", prop) > 0) preset = aaudio_input_preset_t(atoi(prop));  // tests
  AAudioStreamBuilder_setInputPreset(b, preset);
  AAudioStreamBuilder_setDataCallback(b, &Microphone::OnData, this);
  aaudio_result_t r = AAudioStreamBuilder_openStream(b, &stream_);
  AAudioStreamBuilder_delete(b);
  if (r != AAUDIO_OK) {
    LOGE("microphone: %s (is the microphone permission granted?)", AAudio_convertResultToText(r));
    stream_ = nullptr;
    return false;
  }
  block_.clear();
  block_.reserve(nlp::kAudioBlockFrames);
  run_ = true;
  sender_ = std::thread(&Microphone::SendLoop, this);
  AAudioStream_requestStart(stream_);
  LOGI("microphone: %d Hz, input preset %d", AAudioStream_getSampleRate(stream_), int(preset));
  return true;
}

void Microphone::Stop() {
  if (stream_) {
    AAudioStream_requestStop(stream_);
    AAudioStream_close(stream_);
    stream_ = nullptr;
  }
  run_ = false;
  cv_.notify_all();
  if (sender_.joinable()) sender_.join();
  queue_.clear();
}

aaudio_data_callback_result_t Microphone::OnData(AAudioStream*, void* user, void* data, int32_t frames) {
  auto* self = static_cast<Microphone*>(user);
  const int16_t* in = static_cast<const int16_t*>(data);
  for (int32_t i = 0; i < frames; i++) {
    self->block_.push_back(in[i]);
    if (self->block_.size() == nlp::kAudioBlockFrames) {
      std::unique_lock<std::mutex> l(self->mu_, std::try_to_lock);
      if (l.owns_lock() && self->queue_.size() < 20) self->queue_.push_back(self->block_);
      self->block_.clear();
      if (l.owns_lock()) self->cv_.notify_one();
    }
  }
  return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void Microphone::SendLoop() {
  while (run_) {
    std::vector<int16_t> b;
    {
      std::unique_lock<std::mutex> l(mu_);
      cv_.wait(l, [&] { return !queue_.empty() || !run_; });
      if (!run_) break;
      b = std::move(queue_.front());
      queue_.pop_front();
    }
    fn_(b.data(), b.size());
  }
}
