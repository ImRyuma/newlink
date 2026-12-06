// PC side of the NewLink protocol (nl_protocol.h): finds the NewLink headset app on the LAN, connects to it, proves
// that this PC is paired with it (nl_auth.h) and exchanges messages. Used by driver_newlink, newlink_desktop and
// tools/nl_test. The pairing keys come from the file the NewLink PC app keeps (%APPDATA%\NewLink\pairing.txt):
// headsets that are not in it are skipped, so a NewLink headset app of someone else on the network never gets the
// picture.
#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "nl_protocol.h"
#include "tcp_queue.h"

namespace newlink {

class NewLinkLink {
 public:
  using Handler = std::function<void(uint8_t type, const uint8_t* data, size_t size)>;
  // host empty: the address on_host gives (the NewLink PC app's), else the headset's announcement on UDP
  // nlp::kDiscoveryPort. port 0: nlp::kTcpPort, then nlp::kLegacyTcpPort.
  NewLinkLink(std::string host, uint16_t port) : host_(std::move(host)), port_(port) {}
  // The headset's address as the NewLink PC app knows it ("" when it knows none), asked before each connection.
  void on_host(std::function<std::string()> f) { host_fn_ = std::move(f); }
  ~NewLinkLink() { Stop(); }
  void on_log(std::function<void(const std::string&)> f) { log_ = std::move(f); }
  void on_message(Handler f) { handler_ = std::move(f); }
  void on_connection(std::function<void(bool)> f) { on_conn_ = std::move(f); }
  bool Start();
  void Stop();
  bool connected() const { return sock_ != ~uintptr_t(0); }
  const std::string& headset_address() const { return connected_host_; }
  bool Send(uint8_t type, const void* data, size_t size);
  bool SendVideo(const nlp::VideoHeader& h, const uint8_t* data, size_t size);
  // What is still on its way to the headset (RateController).
  TcpSample SampleQueue();

  struct Paired {
    uint8_t id[16];
    uint8_t key[32];
    std::string name;
  };
  struct Pairing {
    bool loaded = false;      // the file exists and names this PC
    uint8_t pc_id[16] = {};
    std::vector<Paired> headsets;
    const Paired* Find(const uint8_t id[16]) const;
  };
  // Reads the NewLink PC app's pairing file (path empty: %APPDATA%\NewLink\pairing.txt).
  static Pairing LoadPairing(const std::string& path = {});

 private:
  void Loop();
  bool Discover(std::string* host, uint16_t* port, int ms);
  bool Authenticate(uintptr_t s, const Pairing& pairing);
  bool TellOnce(const std::string& tag);   // true the first time
  void Log(const std::string& s) { if (log_) log_(s); }
  std::string host_, connected_host_;
  std::vector<std::string> told_;   // headsets already reported (not paired, other version)
  uint16_t port_;
  std::atomic<bool> running_{false};
  std::atomic<uintptr_t> sock_{~uintptr_t(0)};
  std::mutex send_mu_;
  uint64_t written_ = 0;   // bytes sent on the current connection, under send_mu_
  std::thread thread_;
  std::function<void(const std::string&)> log_;
  Handler handler_;
  std::function<void(bool)> on_conn_;
  std::function<std::string()> host_fn_;
};

}  // namespace newlink
