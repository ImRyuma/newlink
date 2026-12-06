#include "decoder.h"
#include "priority.h"

#include <android/hardware_buffer.h>
#include <android/log.h>
#include <media/NdkMediaFormat.h>

#include <cstring>
#include <ctime>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "NewLink", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "NewLink", __VA_ARGS__)

static int64_t NowNs() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return int64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

bool Decoder::Start(uint32_t codec, int width, int height, float fps) {
  Stop();
  const char* mime = codec == nlp::kHevc ? "video/hevc" : codec == nlp::kAv1 ? "video/av01" : "video/avc";
  if (AImageReader_newWithUsage(width, height, AIMAGE_FORMAT_PRIVATE, AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE, kMaxQueued + 6,
                                &reader_) != AMEDIA_OK) {
    LOGE("AImageReader_newWithUsage failed");
    return false;
  }
  AImageReader_ImageListener listener{this, &Decoder::OnImage};
  AImageReader_setImageListener(reader_, &listener);
  ANativeWindow* window = nullptr;
  AImageReader_getWindow(reader_, &window);
  codec_ = AMediaCodec_createDecoderByType(mime);
  if (!codec_) {
    LOGE("no decoder for %s", mime);
    Stop();
    return false;
  }
  AMediaFormat* f = AMediaFormat_new();
  AMediaFormat_setString(f, AMEDIAFORMAT_KEY_MIME, mime);
  AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_WIDTH, width);
  AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_HEIGHT, height);
  AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_MAX_INPUT_SIZE, 4 << 20);
  // Low latency: output each picture as soon as it is decoded. "low-latency" is the Android 11 key; the
  // Qualcomm keys do the same on older systems (PICO OS 5 is Android 10). Unknown keys are ignored.
  AMediaFormat_setInt32(f, "low-latency", 1);
  AMediaFormat_setInt32(f, "vendor.qti-ext-dec-low-latency.enable", 1);
  AMediaFormat_setInt32(f, "vendor.qti-ext-dec-picture-order.enable", 1);
  AMediaFormat_setInt32(f, "priority", 0);  // real time
  // Run the decoder at its highest clock, not just fast enough for `fps`: the tracking cameras share the video
  // hardware, and when they work harder (a bare wall, few features to track) a decoder clocked for 90 fps fell to
  // 100 ms a picture and never caught up. ALVR does the same (Short.MAX_VALUE).
  (void)fps;
  AMediaFormat_setFloat(f, "operating-rate", 32767.0f);
  media_status_t st = AMediaCodec_configure(codec_, f, window, nullptr, 0);
  AMediaFormat_delete(f);
  if (st != AMEDIA_OK || AMediaCodec_start(codec_) != AMEDIA_OK) {
    LOGE("decoder configure/start failed (%d)", st);
    Stop();
    return false;
  }
  char* name = nullptr;
  if (AMediaCodec_getName(codec_, &name) == AMEDIA_OK && name) {
    LOGI("decoder %s for %s %dx%d", name, mime, width, height);
    AMediaCodec_releaseName(codec_, name);
  }
  run_ = true;
  out_thread_ = std::thread(&Decoder::OutputLoop, this);
  return true;
}

void Decoder::Stop() {
  run_ = false;
  if (out_thread_.joinable()) out_thread_.join();
  if (codec_) {
    AMediaCodec_stop(codec_);
    AMediaCodec_delete(codec_);
    codec_ = nullptr;
  }
  if (reader_) {
    AImageReader_setImageListener(reader_, nullptr);
    ClearQueue();
    AImageReader_delete(reader_);
    reader_ = nullptr;
  }
}

bool Decoder::Submit(const nlp::VideoHeader& h, const uint8_t* data, size_t size) {
  if (!codec_) return false;
  if (size > max_au) max_au = uint32_t(size);
  int64_t t0 = NowNs();
  ssize_t idx = AMediaCodec_dequeueInputBuffer(codec_, 20000);
  uint64_t waited = uint64_t(NowNs() - t0);
  if (waited > wait_ns_max) wait_ns_max = waited;
  if (idx < 0) {  // decoder busy: drop the frame (the next key frame request recovers)
    dropped++;
    return false;
  }
  size_t cap = 0;
  uint8_t* buf = AMediaCodec_getInputBuffer(codec_, size_t(idx), &cap);
  if (!buf || cap < size) {
    AMediaCodec_queueInputBuffer(codec_, size_t(idx), 0, 0, 0, 0);
    return false;
  }
  std::memcpy(buf, data, size);
  {
    std::lock_guard<std::mutex> l(mu_);
    FramePose& p = ring_[h.frame % 64];
    p.frame = h.frame;
    std::memcpy(p.pose, h.pose, sizeof p.pose);
    p.pose_time = h.pose_time;
    const bool fovea = (h.flags & nlp::kVideoFovea) != 0;
    p.fovea[0] = fovea ? nlp::FoveaCoord(uint8_t(h.reserved & 0xFF)) : 0.5f;
    p.fovea[1] = fovea ? nlp::FoveaCoord(uint8_t(h.reserved >> 8)) : 0.5f;
    p.queued_ns = NowNs();
    p.ready_ns = 0;
  }
  // The presentation time carries the frame number, so the decoded picture can be matched with its pose.
  return AMediaCodec_queueInputBuffer(codec_, size_t(idx), 0, size, uint64_t(h.frame), 0) == AMEDIA_OK;
}

void Decoder::OutputLoop() {
  RaiseThreadPriority("decoder output");
  while (run_) {
    AMediaCodecBufferInfo info;
    ssize_t idx = AMediaCodec_dequeueOutputBuffer(codec_, &info, 10000);
    if (idx >= 0) {
      uint32_t frame = uint32_t(info.presentationTimeUs);
      AMediaCodec_releaseOutputBuffer(codec_, size_t(idx), info.size != 0);
      int64_t now = NowNs(), queued = 0;
      {
        std::lock_guard<std::mutex> l(mu_);
        FramePose& p = ring_[frame % 64];
        if (p.frame == frame) {
          queued = p.queued_ns;
          p.ready_ns = now;
        }
      }
      if (info.size != 0) {
        if (last_ready_ns_) {   // spacing of the decoded pictures, for the statistics
          int64_t gap = now - last_ready_ns_;
          if (gap < 4000000) bunched++;
          else if (gap > 18000000) gaps++;
        }
        last_ready_ns_ = now;
      }
      decoded++;
      if (queued) decode_ns_sum += uint64_t(now - queued);
    } else if (idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
      AMediaFormat* f = AMediaCodec_getOutputFormat(codec_);
      LOGI("decoder output: %s", AMediaFormat_toString(f));
      AMediaFormat_delete(f);
    }
  }
}

static uint32_t FrameOf(AImage* img) {
  int64_t ts = 0;
  AImage_getTimestamp(img, &ts);  // presentation time in ns = frame number * 1000
  return uint32_t(ts / 1000);
}

// Image reader thread: takes each picture as soon as the decoder hands it over. Left in the reader, a picture is
// replaced by the next one when two arrive within one display frame (the decoder's surface does not wait), which
// lost 10 to 15 pictures a second.
void Decoder::OnImage(void* ctx, AImageReader* reader) {
  auto* d = static_cast<Decoder*>(ctx);
  AImage* img = nullptr;
  while (AImageReader_acquireNextImage(reader, &img) == AMEDIA_OK && img) {
    std::lock_guard<std::mutex> l(d->mu_);
    d->queue_.push_back(img);
    while (d->queue_.size() > kMaxQueued) {   // the render thread is not taking them: keep the newest
      AImage_delete(d->queue_.front());
      d->queue_.pop_front();
      d->skipped++;
    }
    img = nullptr;
  }
}

void Decoder::ClearQueue() {
  std::lock_guard<std::mutex> l(mu_);
  for (AImage* i : queue_) AImage_delete(i);
  queue_.clear();
}

void Decoder::Queued(std::vector<uint32_t>* frames) {
  std::lock_guard<std::mutex> l(mu_);
  frames->clear();
  for (AImage* img : queue_) frames->push_back(FrameOf(img));
}

AImage* Decoder::AcquireNext(FramePose* pose, uint32_t min_frame, uint32_t keep) {
  std::lock_guard<std::mutex> l(mu_);
  // Skip pictures older than the wanted one, and keep at most `keep` waiting behind the one returned: they absorb
  // the jitter of the arrivals without the delay growing.
  while (!queue_.empty() && (int32_t(min_frame - FrameOf(queue_.front())) > 0 || queue_.size() > size_t(keep) + 1)) {
    AImage_delete(queue_.front());
    queue_.pop_front();
    skipped++;
  }
  if (queue_.empty()) return nullptr;
  AImage* img = queue_.front();
  queue_.pop_front();
  uint32_t frame = FrameOf(img);
  const FramePose& p = ring_[frame % 64];
  if (p.frame == frame) *pose = p;
  else { pose->frame = frame; pose_missing++; }
  return img;
}
