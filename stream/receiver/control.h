// Receiver side of the NewLink control channel (../src/nl_control.h): the Windows counterpart of the headset app's
// stream/headset/src/control.h. Hears the PCs that run the NewLink app, asks the chosen one (by default the last PC
// used) to connect, pairs with it (the code is printed in the receiver's console) or checks that it is paired, and
// asks it to start SteamVR.
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "sock.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../src/nl_control.h"
#include "pairing.h"

namespace nlr {

class Control {
 public:
  using Id = std::array<uint8_t, 16>;
  struct Pc {
    Id id{};
    std::string name;
    std::string address;
    uint32_t flags = 0;
    int64_t last_seen_ms = 0;
  };
  struct Snapshot {
    std::vector<Pc> pcs;      // heard during the last few seconds
    bool has_last = false;
    std::string last_name;
    bool wanting = false;
    Id wanted{};
    bool wanted_last = false; // the PC wanted is the last one used
    bool connected = false;   // connected to a paired PC
    std::string connected_name;
    bool pairing = false;     // a PC that is not paired yet asked to pair: type pairing_code in NewLink on that PC
    std::string pairing_code;
    bool pairing_wrong = false;
    uint32_t flags = 0;       // PcFlags of the connected PC
    uint32_t session = 0;     // counts the paired connections
    int launch_target = 0, launch_result = -1;
  };

  ~Control() { Stop(); }
  void Start(Pairing* pairing, const std::string& name, LogFn log);
  void Stop();
  Snapshot Get();
  void Choose(const Id& id);   // connect to this PC (becomes the last PC once paired)
  bool Launch(uint32_t target);
  void SetCapabilities(const nlc::Capabilities& c);
  void SendTelemetry(const nlc::Telemetry& t);

 private:
  void UdpLoop();
  void TcpLoop();
  void Serve(SOCKET c);
  bool SendLocked(uint8_t type, const void* data, size_t size);
  bool OnSecurity(uint8_t type, const uint8_t* data, size_t size);   // under mu_; false: close
  void NewCode();
  void Authorized();
  void SaveLast();
  void Log(const std::string& s) { if (log_) log_(s); }

  Pairing* pairing_ = nullptr;
  std::string name_;
  LogFn log_;
  Id self_{};
  std::mutex mu_;
  std::vector<Pc> pcs_;
  bool has_last_ = false;
  Id last_id_{};
  std::string last_name_;
  bool wanting_ = false;
  Id wanted_{};
  SOCKET client_ = INVALID_SOCKET;   // under mu_
  bool authed_ = false;
  uint32_t session_ = 0;
  Id pc_id_{};
  uint8_t pc_nonce_[16] = {}, hs_nonce_[16] = {};
  std::string code_;
  int tries_ = 0;
  bool wrong_ = false;
  std::string connected_name_;
  uint32_t flags_ = 0;
  nlc::Capabilities caps_{};
  bool have_caps_ = false;
  int launch_target_ = 0, launch_result_ = -1;
  std::atomic<bool> run_{false};
  std::atomic<SOCKET> udp_{INVALID_SOCKET}, listen_{INVALID_SOCKET};
  std::thread udp_thread_, tcp_thread_;
};

}  // namespace nlr
