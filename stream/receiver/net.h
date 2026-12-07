// Receiver side of the NewLink stream (../src/nl_protocol.h): the Windows counterpart of the headset app's
// stream/headset/src/net.h. Announces the receiver on the LAN, accepts the sending PC's driver_newlink over TCP once it
// proved it is paired with this receiver (nl_auth.h), hands the received messages to a callback and sends tracking,
// headset info and statistics.
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "sock.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "../src/nl_protocol.h"
#include "pairing.h"

namespace nlr {

class StreamNet {
 public:
  using Handler = std::function<void(uint8_t type, const uint8_t* data, size_t size)>;
  ~StreamNet() { Stop(); }
  void Start(Pairing* pairing, const std::string& name, Handler on_message, std::function<void(bool)> on_connection,
             LogFn log);
  void Stop();
  bool connected() const { return client_ != INVALID_SOCKET; }
  bool Send(uint8_t type, const void* data, size_t size);
  std::atomic<uint64_t> bytes_received{0};

 private:
  void AnnounceLoop();
  void ServeLoop();
  bool Authenticate(SOCKET c, const std::string& ip);   // sets pc_
  void Log(const std::string& s) { if (log_) log_(s); }
  Pairing* pairing_ = nullptr;
  Pairing::Id pc_{};
  std::string name_;
  Handler on_message_;
  std::function<void(bool)> on_connection_;
  LogFn log_;
  std::atomic<bool> run_{false};
  std::atomic<SOCKET> listen_{INVALID_SOCKET}, client_{INVALID_SOCKET};
  std::mutex send_mu_;
  std::thread announce_thread_, serve_thread_;
};

}  // namespace nlr
