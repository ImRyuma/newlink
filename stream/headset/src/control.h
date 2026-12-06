// Headset side of the NewLink control channel (../../src/nl_control.h): hears the PCs that run the NewLink app,
// asks the chosen one (by default the last PC used) to connect, pairs with it (a code shown on the panel) or checks
// that it is paired, and sends it the panel's requests.
#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../../src/nl_control.h"
#include "pairing.h"

class Control {
 public:
  using Id = std::array<uint8_t, 16>;
  struct Pc {
    Id id{};
    std::string name;
    uint32_t flags = 0;
    int64_t last_seen_ns = 0;
    bool last_used = false;   // the PC the headset reconnects to by itself
  };
  struct Snapshot {
    std::vector<Pc> pcs;      // heard during the last few seconds, last used first
    bool has_last = false;    // a PC was used before
    std::string last_name;
    Pc wanted;                // the PC being connected to (id all zero: none)
    bool wanting = false;
    bool connected = false;   // connected to a paired PC
    std::string connected_name;
    // A PC that is not paired yet asked to pair: the code to type in NewLink on that PC.
    bool pairing = false;
    std::string pairing_code;
    std::string pairing_pc;
    bool pairing_wrong = false;   // the last code typed on the PC was wrong
    uint32_t flags = 0;       // PcFlags of the connected PC
    int launch_target = 0;    // last Launch sent, 0 when none is waiting
    int launch_result = -1;   // its nlc::Result, -1 while waiting
    int64_t launch_ns = 0;
  };

  ~Control() { Stop(); }
  // files_dir: the app's private directory (headset id and last PC are kept there).
  void Start(const std::string& files_dir, const std::string& headset_name);
  void Stop();
  Snapshot Get();
  void Choose(const Id& id);    // connect to this PC (becomes the last PC once connected)
  void ShowList();              // stop waiting for the last PC (the user wants another one)
  bool Launch(uint32_t target);
  // What this headset is and can do, sent to the PC after Hello (and now, when a PC is connected).
  void SetCapabilities(const nlc::Capabilities& c);
  // The headset's state and stream statistics, sent when a PC is connected (dropped otherwise). Both activities send
  // them once a second; while the immersive one (vr = true) does, the window's are dropped: they would tell the PC
  // that nothing streams.
  void SendTelemetry(const nlc::Telemetry& t, bool vr = false);

 private:
  void UdpLoop();
  void TcpLoop();
  std::chrono::steady_clock::time_point vr_telemetry_{};   // last telemetry of the immersive activity, under mu_
  void Serve(int c);
  bool SendLocked(uint8_t type, const void* data, size_t size);
  void SaveLast();
  // Under mu_: pairing and authentication messages (nl_control.h, kAuth .. kPairResult). False: close.
  bool OnSecurity(uint8_t type, const uint8_t* data, size_t size);
  void NewCode();
  void Authorized();

  std::string dir_, name_;
  Id headset_id_{};
  std::mutex mu_;
  std::vector<Pc> pcs_;
  bool has_last_ = false;
  Id last_id_{};
  std::string last_name_;
  bool wanting_ = false;
  Id wanted_{};
  int client_ = -1;             // under mu_
  bool authed_ = false;         // the PC on client_ proved it is paired
  Id pc_id_{};                  // the PC on client_
  uint8_t pc_nonce_[16] = {}, hs_nonce_[16] = {};
  std::string code_;            // shown while pairing
  int tries_ = 0;
  bool wrong_ = false;
  std::string connected_name_;
  uint32_t flags_ = 0;
  nlc::Capabilities caps_{};
  bool have_caps_ = false;
  int launch_target_ = 0, launch_result_ = -1;
  int64_t launch_ns_ = 0;
  std::atomic<bool> run_{false};
  std::atomic<int> udp_{-1}, listen_{-1};
  std::thread udp_thread_, tcp_thread_;
};
