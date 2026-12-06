// Hardware video decoder for one eye: MediaCodec in low-latency mode, decoding into an AImageReader whose
// pictures are GPU buffers (AHardwareBuffer), sampled by the renderer without any copy.
#pragma once
#include <media/NdkImageReader.h>
#include <media/NdkMediaCodec.h>

#include <atomic>
#include <deque>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

#include "../../src/nl_protocol.h"

struct FramePose {
  uint32_t frame = 0;
  float pose[7] = {0, 0, 0, 1, 0, 0, 0};
  int64_t pose_time = 0;
  int64_t queued_ns = 0;  // CLOCK_MONOTONIC when the access unit was queued
  int64_t ready_ns = 0;   // CLOCK_MONOTONIC when the decoded picture was handed to the image reader
  float fovea[2] = {0.5f, 0.5f};   // centre zone of the edge compression (VideoHeader, kVideoFovea)
};

class Decoder {
 public:
  ~Decoder() { Stop(); }
  bool Start(uint32_t codec, int width, int height, float fps);
  void Stop();
  bool running() const { return codec_ != nullptr; }
  // Network thread: queue one access unit. Waits up to 20 ms for an input buffer.
  bool Submit(const nlp::VideoHeader& h, const uint8_t* data, size_t size);
  // Render thread, once per display frame: the next decoded picture (at least `min_frame`), or nullptr when none
  // is waiting. One picture per display frame, so pictures that arrive two in one display period are shown one
  // after the other instead of one being dropped; older pictures are skipped when more than `keep` newer ones wait. The
  // returned image is owned by the caller (AImage_delete it once it is no longer drawn).
  AImage* AcquireNext(FramePose* pose, uint32_t min_frame, uint32_t keep);
  // Render thread: frame numbers of the decoded pictures waiting, oldest first.
  void Queued(std::vector<uint32_t>* frames);

  std::atomic<uint32_t> decoded{0};
  std::atomic<uint32_t> skipped{0};
  std::atomic<uint32_t> bunched{0};  // pictures decoded less than 4 ms after the previous one
  std::atomic<uint32_t> gaps{0};     // pictures decoded more than 18 ms after the previous one
  std::atomic<uint64_t> decode_ns_sum{0};
  std::atomic<uint32_t> dropped{0};       // access units not queued (no input buffer within 20 ms)
  std::atomic<uint32_t> pose_missing{0};  // shown pictures whose pose was no longer in the ring
  std::atomic<uint32_t> max_au{0};        // largest access unit, bytes
  std::atomic<uint64_t> wait_ns_max{0};   // longest wait for an input buffer

 private:
  static constexpr size_t kMaxQueued = 5;
  static void OnImage(void* ctx, AImageReader* reader);
  void ClearQueue();
  void OutputLoop();
  AMediaCodec* codec_ = nullptr;
  AImageReader* reader_ = nullptr;
  std::thread out_thread_;
  std::atomic<bool> run_{false};
  int64_t last_ready_ns_ = 0;
  std::mutex mu_;
  FramePose ring_[64];
  std::deque<AImage*> queue_;   // decoded pictures not yet shown, oldest first
};
