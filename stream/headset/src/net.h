// Headset side of the NewLink protocol: announces the headset on the LAN, accepts one PC over TCP once it proved it
// is paired with this headset (nl_auth.h, pairing.h), hands the received messages to a callback and sends tracking,
// headset info and statistics.
#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../../src/nl_protocol.h"

class Net {
 public:
  using Handler = std::function<void(uint8_t type, const uint8_t* data, size_t size)>;
  ~Net() { Stop(); }
  void Start(const std::string& device_name, Handler on_message, std::function<void(bool)> on_connection);
  void Stop();
  bool connected() const { return client_ >= 0; }
  bool Send(uint8_t type, const void* data, size_t size);
  std::atomic<uint64_t> bytes_received{0};

 private:
  void AnnounceLoop();
  void ServeLoop();
  bool Authenticate(int c, const char* ip);   // sets pc_
  std::array<uint8_t, 16> pc_{};   // the connected PC, to close the stream if its key is removed
  std::string name_;
  Handler on_message_;
  std::function<void(bool)> on_connection_;
  std::atomic<bool> run_{false};
  std::atomic<int> listen_{-1};
  std::atomic<int> client_{-1};
  std::mutex send_mu_;
  std::thread announce_thread_, serve_thread_;
};
