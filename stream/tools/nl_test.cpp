// nl_test: streams a test picture to the NewLink headset app (stream/headset) with NewLink's protocol, and prints
// what the headset sends back (headset info, tracking, buttons, statistics). No SteamVR needed.
//   nl_test [headset-ip] [--seconds N] [--kbps N] [--fps N] [--size N] [--h264] [--sync]
//   --sync locks the frame timing to the headset (FramePacer), as the driver does
//   --audio sends the PC's default output to the headset; --mic asks for the headset microphone and prints its level
//   (--mic-device <name|auto> also plays it on that output device; --mic-no-ns turns off the headset's noise suppression)
//   --tone plays a test signal on the headset (2 s on, 2 s off) and, with --mic, measures how much of it the
//   microphone picks up (the echo the PC would hear back)
//   --pc-signal <noise|chords> --pc-device <name> plays the same 2 s on, 2 s off signal on a PC output instead (a
//   noise source outside the headset, to measure the noise suppressor), measured the same way with --mic
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d11_1.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../src/audio.h"
#include "../src/encoder_mf.h"
#include "../src/frame_pacer.h"
#include "../src/newlink_link.h"

using Microsoft::WRL::ComPtr;
using namespace newlink;

namespace {
std::mutex g_mu;
nlp::Tracking g_track{};
nlp::HeadsetInfo g_info{};
std::atomic<bool> g_have_info{false}, g_key{false};
std::atomic<int> g_tracking_count{0};
std::atomic<uint64_t> g_rtt_ns{0};
uint32_t g_buttons_prev[2] = {0, 0};
FramePacer g_pacer;
int64_t g_period_ns = 11111111;
bool g_sync = false;
std::atomic<uint32_t> g_mic_blocks{0}, g_mic_peak{0};
AudioPlayback g_mic_out, g_pc_out;
// Echo measurement: microphone energy while the test signal plays and while it is silent.
std::atomic<int64_t> g_tone_start_ns{0};
std::mutex g_echo_mu;
double g_echo_sum[2] = {0, 0};
uint64_t g_echo_n[2] = {0, 0};

uint64_t Now() {
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now().time_since_epoch()).count());
}

// Test picture: grid, eye colour, centre cross and a marker in each corner.
std::vector<uint32_t> Pattern(int n, int eye) {
  std::vector<uint32_t> px(size_t(n) * n);
  for (int y = 0; y < n; y++)
    for (int x = 0; x < n; x++) {
      bool grid = (x % 92) < 3 || (y % 92) < 3;
      bool cross = std::abs(x - n / 2) < 4 || std::abs(y - n / 2) < 4;
      uint32_t base = eye == 0 ? 0xFF402020u : 0xFF202040u;
      uint32_t c = cross ? 0xFF00FFFFu : grid ? 0xFFE0E0E0u : base;
      if (x < 60 && y < 60) c = 0xFF00FF00u;            // top left: green
      if (x > n - 60 && y < 60) c = 0xFF0000FFu;        // top right: red
      if (x < 60 && y > n - 60) c = 0xFFFF0000u;        // bottom left: blue
      if (x > n - 60 && y > n - 60) c = 0xFFFFFFFFu;    // bottom right: white
      px[size_t(y) * n + x] = c;
    }
  return px;
}

void OnMessage(uint8_t type, const uint8_t* d, size_t n) {
  switch (type) {
    case nlp::kHeadsetInfo:
      if (n >= sizeof(nlp::HeadsetInfo)) {
        nlp::HeadsetInfo i;
        std::memcpy(&i, d, sizeof i);
        float ipd = std::fabs(i.eye_offset[1][0] - i.eye_offset[0][0]);
        std::printf("headset: %.32s, recommended %ux%u, %.0f Hz, IPD %.1f mm\n  FOV left eye  L %.3f R %.3f U %.3f D %.3f\n"
                    "  FOV right eye L %.3f R %.3f U %.3f D %.3f\n", i.name, i.recommended_width, i.recommended_height,
                    i.refresh_hz, ipd * 1000, i.fov[0][0], i.fov[0][1], i.fov[0][2], i.fov[0][3], i.fov[1][0],
                    i.fov[1][1], i.fov[1][2], i.fov[1][3]);
        std::lock_guard<std::mutex> l(g_mu);
        g_info = i;
        g_have_info = true;
      }
      break;
    case nlp::kTracking:
      if (n >= sizeof(nlp::Tracking)) {
        g_pacer.OnHeadsetFrame();
        std::lock_guard<std::mutex> l(g_mu);
        std::memcpy(&g_track, d, sizeof g_track);
        g_tracking_count++;
        for (int h = 0; h < 2; h++) {
          uint32_t b = g_track.hand[h].buttons;
          if (b != g_buttons_prev[h]) {
            std::printf("%s buttons 0x%02x  trigger %.2f grip %.2f stick %.2f %.2f\n", h ? "right" : "left ", b,
                        g_track.hand[h].trigger, g_track.hand[h].grip, g_track.hand[h].stick_x, g_track.hand[h].stick_y);
            g_buttons_prev[h] = b;
          }
        }
      }
      break;
    case nlp::kStats:
      if (n >= sizeof(nlp::Stats)) {
        nlp::Stats s;
        std::memcpy(&s, d, sizeof s);
        if (g_sync) g_pacer.OnStats(s.slack_p05_ms, s.frames_shown, g_period_ns);
        std::printf("headset: received %u, shown %u, replaced %u, decode %.2f ms, slack min %.2f avg %.2f ms, RTT %.1f ms%s\n",
                    s.frames_received, s.frames_shown, s.frames_replaced, s.decode_ms, s.slack_min_ms, s.slack_avg_ms,
                    g_rtt_ns / 1e6, g_sync ? (g_pacer.locked() ? ", locked" : ", locking") : "");
      }
      break;
    case nlp::kPong:
      if (n >= sizeof(nlp::Pong)) {
        nlp::Pong p;
        std::memcpy(&p, d, sizeof p);
        g_rtt_ns = Now() - p.pc_time_ns;
      }
      break;
    case nlp::kKeyFrameRequest:
      g_key = true;
      break;
    case nlp::kMicrophone:
      if (n >= sizeof(nlp::AudioHeader)) {
        nlp::AudioHeader h;
        std::memcpy(&h, d, sizeof h);
        const int16_t* s = reinterpret_cast<const int16_t*>(d + sizeof h);
        size_t count = (n - sizeof h) / 2;
        uint32_t peak = 0;
        for (size_t i = 0; i < count; i++) peak = std::max<uint32_t>(peak, uint32_t(std::abs(int(s[i]))));
        if (peak > g_mic_peak) g_mic_peak = peak;
        g_mic_blocks++;
        if (int64_t t0 = g_tone_start_ns.load()) {
          // Skip 400 ms after each switch (network and audio latency, echo tail).
          double ph = std::fmod((FramePacer::Now() - t0) / 1e9, 4.0);
          int bucket = ph >= 0.4 && ph < 2.0 ? 1 : ph >= 2.4 ? 0 : -1;
          if (bucket >= 0) {
            double e = 0;
            for (size_t i = 0; i < count; i++) e += double(s[i]) * s[i];
            std::lock_guard<std::mutex> l(g_echo_mu);
            g_echo_sum[bucket] += e;
            g_echo_n[bucket] += count;
          }
        }
        if (h.channels == 1) {
          std::vector<int16_t> st(count * 2);
          for (size_t i = 0; i < count; i++) st[i * 2] = st[i * 2 + 1] = s[i];
          g_mic_out.Push(st.data(), count);
        }
      }
      break;
    default:
      break;
  }
}
}  // namespace

int main(int argc, char** argv) {
  std::string host;
  int seconds = 60, size = 0, kbps = 30000, fps = 0;
  bool h264 = false, audio = false, mic = false, mic_no_ns = false, tone = false;
  std::string mic_device, pc_device, pc_signal = "chords";
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    auto next = [&] { return i + 1 < argc ? std::atoi(argv[++i]) : 0; };
    if (a == "--seconds") seconds = next();
    else if (a == "--kbps") kbps = next();
    else if (a == "--fps") fps = next();
    else if (a == "--size") size = next();
    else if (a == "--h264") h264 = true;
    else if (a == "--sync") g_sync = true;
    else if (a == "--audio") audio = true;
    else if (a == "--mic") mic = true;
    else if (a == "--mic-no-ns") mic = mic_no_ns = true;
    else if (a == "--tone") tone = true;
    else if (a == "--mic-device" && i + 1 < argc) { mic = true; mic_device = argv[++i]; }
    else if (a == "--pc-device" && i + 1 < argc) pc_device = argv[++i];
    else if (a == "--pc-signal" && i + 1 < argc) pc_signal = argv[++i];
    else if (a[0] != '-') host = a;
  }
  NewLinkLink link(host, 0);
  link.on_log([](const std::string& s) { std::printf("[link] %s\n", s.c_str()); std::fflush(stdout); });
  link.on_message(OnMessage);
  if (!link.Start()) return 1;
  std::printf("waiting for the NewLink headset app%s...\n", host.empty() ? " (discovery)" : "");
  while (!g_have_info) Sleep(50);
  if (!size) size = int(g_info.recommended_width) & ~15;
  if (!fps) fps = int(g_info.refresh_hz + 0.5f);
  if (fps <= 0) fps = 72;

  ComPtr<ID3D11Device> dev;
  ComPtr<ID3D11DeviceContext> ctx;
  D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
  if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                               D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT, &fl, 1,
                               D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
    std::printf("D3D11CreateDevice failed\n");
    return 1;
  }
  ComPtr<ID3D10Multithread> mt;
  if (SUCCEEDED(ctx.As(&mt))) mt->SetMultithreadProtected(TRUE);
  ComPtr<ID3D11DeviceContext1> ctx1;
  ctx.As(&ctx1);

  ComPtr<ID3D11Texture2D> eye_tex[2];
  ComPtr<ID3D11RenderTargetView> eye_rtv[2];
  Nv12Converter conv[2];
  MfEncoder enc[2];
  EncoderConfig ec;
  ec.width = ec.height = size;
  ec.fps = fps;
  ec.bitrate_kbps = kbps;
  ec.hevc = !h264;
  for (int e = 0; e < 2; e++) {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = td.Height = UINT(size);
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    auto px = Pattern(size, e);
    D3D11_SUBRESOURCE_DATA sd{px.data(), UINT(size * 4), 0};
    dev->CreateTexture2D(&td, &sd, &eye_tex[e]);
    dev->CreateRenderTargetView(eye_tex[e].Get(), nullptr, &eye_rtv[e]);
    std::string err;
    if (!conv[e].Init(dev.Get(), ctx.Get(), size, size, td.Format, size, size, &err)) { std::printf("converter: %s\n", err.c_str()); return 1; }
    if (!enc[e].Init(dev.Get(), ec, &err)) { std::printf("encoder: %s\n", err.c_str()); return 1; }
  }
  std::printf("encoder: %s, %dx%d per eye, %d fps, %d kb/s per eye\n", enc[0].name().c_str(), size, size, fps, kbps);

  nlp::StreamConfig sc{};
  sc.codec = h264 ? nlp::kH264 : nlp::kHevc;
  sc.width = sc.height = uint32_t(size);
  sc.fps = float(fps);
  sc.bitrate_kbps = uint32_t(kbps);
  sc.audio = (audio || tone ? nlp::kAudioToHeadset : 0u) | (mic ? nlp::kMicToPc : 0u) |
             (mic_no_ns ? nlp::kMicNoNoiseSuppression : 0u);
  link.Send(nlp::kStreamConfig, &sc, sizeof sc);
  auto log = [](const std::string& s) { std::printf("[audio] %s\n", s.c_str()); };
  AudioCapture capture;
  std::atomic<uint32_t> audio_seq{0};
  if (audio)
    capture.Start("", [&](const int16_t* pcm, size_t frames) {
      std::vector<uint8_t> m(sizeof(nlp::AudioHeader) + frames * 4);
      nlp::AudioHeader h{audio_seq++, 2, uint16_t(frames)};
      std::memcpy(m.data(), &h, sizeof h);
      std::memcpy(m.data() + sizeof h, pcm, frames * 4);
      link.Send(nlp::kAudio, m.data(), m.size());
    }, log);
  if (mic_device == "auto") {  // the driver's choice: the first virtual audio cable found
    mic_device = FindVirtualCable();
    std::printf("virtual audio cable: %s\n", mic_device.empty() ? "none" : mic_device.c_str());
  }
  if (!mic_device.empty()) g_mic_out.Start(mic_device, log);
  const bool pc = !pc_device.empty(), noise = pc_signal == "noise";
  if (pc && !g_pc_out.Start(pc_device, log)) { std::printf("no PC output matches \"%s\"\n", pc_device.c_str()); return 1; }
  if (pc) tone = true;  // the signal timing below, sent to the PC output instead of the headset
  // Test signal: chords of three random tones changing every 125 ms (closer to music or speech than a steady
  // tone, which a noise suppressor would remove), peak about 0.9 of full scale.
  std::atomic<bool> tone_run{tone};
  std::thread tone_thread;
  if (tone)
    tone_thread = std::thread([&] {
      const double kPi = 3.14159265358979;
      double freq[3] = {440, 550, 660}, phase[3] = {0, 0, 0};
      uint32_t rng = 12345;
      auto rnd = [&] { rng = rng * 1664525u + 1013904223u; return (rng >> 8) / double(1 << 24); };
      Sleep(500);  // after the headset starts its audio output
      int64_t t0 = FramePacer::Now(), next = t0;
      g_tone_start_ns = t0;
      uint64_t sample = 0;
      std::vector<uint8_t> m(sizeof(nlp::AudioHeader) + nlp::kAudioBlockFrames * 4);
      while (tone_run) {
        int16_t* pcm = reinterpret_cast<int16_t*>(m.data() + sizeof(nlp::AudioHeader));
        for (uint32_t i = 0; i < nlp::kAudioBlockFrames; i++, sample++) {
          if (sample % (nlp::kAudioRate / 8) == 0)
            for (double& f : freq) f = 200 * std::pow(15.0, rnd());  // 200 Hz to 3 kHz
          bool on = (sample / (2 * nlp::kAudioRate)) % 2 == 0;
          double v = 0;
          if (noise) {
            v = (rnd() + rnd() + rnd() + rnd() - 2) * 1.2;  // steady noise, like a fan (about 0.35 RMS)
          } else {
            for (int k = 0; k < 3; k++) {
              phase[k] += 2 * kPi * freq[k] / nlp::kAudioRate;
              v += std::sin(phase[k]);
            }
          }
          int16_t x = on ? int16_t(std::fmax(-1.0, std::fmin(1.0, v * 0.3)) * 32767) : 0;
          pcm[i * 2] = pcm[i * 2 + 1] = x;
        }
        if (pc) {
          g_pc_out.Push(reinterpret_cast<int16_t*>(m.data() + sizeof(nlp::AudioHeader)), nlp::kAudioBlockFrames);
        } else {
          nlp::AudioHeader h{audio_seq++, 2, uint16_t(nlp::kAudioBlockFrames)};
          std::memcpy(m.data(), &h, sizeof h);
          link.Send(nlp::kAudio, m.data(), m.size());
        }
        next += 10'000'000;
        FramePacer::SleepUntil(next);
      }
    });
  auto echo_report = [&] {
    std::lock_guard<std::mutex> l(g_echo_mu);
    if (!g_echo_n[0] || !g_echo_n[1]) return;
    auto db = [](double sum, uint64_t n) { return 10 * std::log10(sum / double(n) / (32768.0 * 32768.0) + 1e-12); };
    double on = db(g_echo_sum[1], g_echo_n[1]), off = db(g_echo_sum[0], g_echo_n[0]);
    std::printf("echo: microphone %.1f dBFS while the signal plays, %.1f dBFS in silence (%.1f dB above)\n", on, off,
                on - off);
  };
  Sleep(300);  // the headset sets up its decoders

  using clock = std::chrono::steady_clock;
  auto start = clock::now();
  g_period_ns = 1'000'000'000LL / fps;
  int64_t next_ns = FramePacer::Now();
  uint32_t frame = 0;
  double enc_ms_sum = 0;
  std::vector<uint8_t> out;
  const float black[4] = {0, 0, 0, 1}, white[4] = {1, 1, 1, 1};
  int marker_prev = -1;
  bool force_key = true;
  while (clock::now() - start < std::chrono::seconds(seconds) && link.connected()) {
    nlp::VideoHeader vh{};
    {
      std::lock_guard<std::mutex> l(g_mu);
      std::memcpy(vh.pose, g_track.head, sizeof vh.pose);
      vh.pose_time = g_track.time;
    }
    if (vh.pose[3] == 0 && vh.pose[0] == 0) vh.pose[3] = 1;  // no tracking yet
    int pos = int((frame % uint32_t(fps)) * (size - 120) / fps);  // white square sliding once per second
    for (int e = 0; e < 2 && ctx1; e++) {
      if (marker_prev >= 0) { D3D11_RECT r{marker_prev, size / 2 + 40, marker_prev + 80, size / 2 + 120}; ctx1->ClearView(eye_rtv[e].Get(), black, &r, 1); }
      D3D11_RECT r{pos, size / 2 + 40, pos + 80, size / 2 + 120};
      ctx1->ClearView(eye_rtv[e].Get(), white, &r, 1);
    }
    marker_prev = pos;
    if (g_key.exchange(false)) force_key = true;
    for (int e = 0; e < 2; e++) {
      auto t0 = clock::now();
      ID3D11Texture2D* nv12 = conv[e].Convert(eye_tex[e].Get());
      if (!nv12 || !enc[e].Encode(nv12, int64_t(frame) * 10'000'000 / fps, force_key, out)) { std::printf("encode failed\n"); return 1; }
      enc_ms_sum += std::chrono::duration<double, std::milli>(clock::now() - t0).count();
      vh.eye = uint8_t(e);
      vh.flags = force_key ? 1 : 0;
      vh.frame = frame;
      link.SendVideo(vh, out.data(), out.size());
    }
    force_key = false;
    frame++;
    if (frame % uint32_t(fps) == 0) {
      nlp::Ping p{Now()};
      link.Send(nlp::kPing, &p, sizeof p);
      nlp::Tracking t;
      { std::lock_guard<std::mutex> l(g_mu); t = g_track; }
      std::printf("PC: frames %u, encode %.2f ms per eye, tracking msgs %d, head %s pos %.3f %.3f %.3f\n", frame,
                  enc_ms_sum / (2.0 * fps), g_tracking_count.exchange(0), (t.head_flags & 1) ? "ok" : "invalid",
                  t.head[4], t.head[5], t.head[6]);
      if (audio || mic || tone)
        std::printf("audio: %u blocks sent; microphone: %u blocks received, peak %.1f %%\n", audio_seq.exchange(0),
                    g_mic_blocks.exchange(0), g_mic_peak.exchange(0) * 100.0 / 32768);
      if (tone && mic && frame % (4 * uint32_t(fps)) == 0) echo_report();
      std::fflush(stdout);
      enc_ms_sum = 0;
    }
    next_ns = g_sync ? g_pacer.Next(next_ns, g_period_ns) : next_ns + g_period_ns;
    FramePacer::SleepUntil(next_ns);
  }
  tone_run = false;
  if (tone_thread.joinable()) tone_thread.join();
  if (tone && mic) echo_report();
  link.Stop();
  return 0;
}
