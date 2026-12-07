// SPDX-License-Identifier: GPL-3.0-or-later
#include "net.h"

#include "../src/nl_auth.h"

#include <chrono>
#include <cstring>
#include <vector>

namespace nlr {

void StreamNet::Start(Pairing* pairing, const std::string& name, Handler on_message,
                      std::function<void(bool)> on_connection, LogFn log) {
  pairing_ = pairing;
  name_ = name;
  on_message_ = std::move(on_message);
  on_connection_ = std::move(on_connection);
  log_ = std::move(log);
  run_ = true;
  announce_thread_ = std::thread(&StreamNet::AnnounceLoop, this);
  serve_thread_ = std::thread(&StreamNet::ServeLoop, this);
}

void StreamNet::Stop() {
  run_ = false;
  SOCKET l = listen_.exchange(INVALID_SOCKET);
  if (l != INVALID_SOCKET) closesocket(l);
  {
    std::lock_guard<std::mutex> g(send_mu_);
    SOCKET c = client_;
    if (c != INVALID_SOCKET) shutdown(c, SD_BOTH);
  }
  if (announce_thread_.joinable()) announce_thread_.join();
  if (serve_thread_.joinable()) serve_thread_.join();
}

void StreamNet::AnnounceLoop() {
  SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  BOOL one = TRUE;
  setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&one), sizeof one);
  sockaddr_in to{};
  to.sin_family = AF_INET;
  to.sin_port = htons(nlp::kDiscoveryPort);
  to.sin_addr.s_addr = INADDR_BROADCAST;
  nlp::Announce a{};
  a.magic = nlp::kMagic;
  a.version = nlp::kVersion;
  a.tcp_port = nlp::kTcpPort;
  std::strncpy(a.name, name_.c_str(), sizeof a.name - 1);
  const Pairing::Id id = pairing_->id();
  std::memcpy(a.headset_id, id.data(), 16);
  while (run_) {
    if (client_ == INVALID_SOCKET)
      sendto(s, reinterpret_cast<const char*>(&a), sizeof a, 0, reinterpret_cast<sockaddr*>(&to), sizeof to);
    for (int i = 0; i < 10 && run_; i++) std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  closesocket(s);
}

void StreamNet::ServeLoop() {
  SOCKET l = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(nlp::kTcpPort);
  addr.sin_addr.s_addr = INADDR_ANY;
  if (bind(l, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 || listen(l, 1) != 0) {
    Log("stream: cannot listen on TCP " + std::to_string(nlp::kTcpPort) +
        " (the NewLink driver of this PC's SteamVR may be streaming)");
    closesocket(l);
    return;
  }
  listen_ = l;
  std::vector<uint8_t> buf;
  while (run_) {
    sockaddr_in peer{};
    int len = sizeof peer;
    SOCKET c = accept(l, reinterpret_cast<sockaddr*>(&peer), &len);
    if (c == INVALID_SOCKET) continue;
    BOOL one = TRUE;
    setsockopt(c, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
    int rcv = 4 << 20;
    setsockopt(c, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcv), sizeof rcv);
    char ip[32] = "";
    inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof ip);
    if (!Authenticate(c, ip)) {
      closesocket(c);
      continue;
    }
    SetTimeouts(c, 0, 200);   // a stalled PC must not block the frame loop for long
    Log(std::string("stream: PC connected from ") + ip);
    client_ = c;
    if (on_connection_) on_connection_(true);
    uint32_t removals = pairing_->removals();
    for (;;) {
      if (pairing_->removals() != removals) {   // a key went (control.cpp): still this PC's?
        removals = pairing_->removals();
        if (!pairing_->Find(pc_, nullptr)) {
          Log("stream: the PC forgot this receiver, stream closed");
          break;
        }
      }
      uint8_t head[5];
      if (!RecvAll(c, head, 5)) break;
      uint32_t n;
      std::memcpy(&n, head + 1, 4);
      if (n > nlp::kMaxPayload) break;
      buf.resize(n);
      if (n && !RecvAll(c, buf.data(), n)) break;
      bytes_received += n + 5;
      on_message_(head[0], buf.data(), n);
    }
    Log("stream: PC disconnected");
    {
      std::lock_guard<std::mutex> g(send_mu_);
      client_ = INVALID_SOCKET;
    }
    closesocket(c);
    if (on_connection_) on_connection_(false);
  }
}

// nl_protocol.h kAuthPc / kAuthHeadset / kAuthConfirm: the PC must know the key this receiver shares with it.
bool StreamNet::Authenticate(SOCKET c, const std::string& ip) {
  SetTimeouts(c, 5000, 5000);
  uint8_t head[5], buf[128];
  uint32_t n = 0;
  auto read = [&](uint8_t want, size_t size) {
    if (!RecvAll(c, head, 5)) return false;
    std::memcpy(&n, head + 1, 4);
    if (head[0] != want || n < size || n > sizeof buf) return false;
    return RecvAll(c, buf, n);
  };
  if (!read(nlp::kAuthPc, sizeof(nlp::AuthPc))) {
    Log("stream: " + ip + " did not prove it is paired");
    return false;
  }
  nlp::AuthPc ap;
  std::memcpy(&ap, buf, sizeof ap);
  Pairing::Id pc;
  std::memcpy(pc.data(), ap.pc_id, 16);
  const Pairing::Id self = pairing_->id();
  Pairing::Key key;
  nlp::AuthHeadset ah{};
  std::memcpy(ah.headset_id, self.data(), 16);
  Pairing::Random(ah.nonce, 16);
  if (!pairing_->Find(pc, &key)) {
    ah.result = nlp::kAuthUnknownPc;
    SendFramed(c, nlp::kAuthHeadset, &ah, sizeof ah);
    Log("stream: " + ip + " is not paired with this receiver");
    return false;
  }
  ah.result = nlp::kAuthOk;
  nla::Proof(key.data(), 32, "nlp-hs", ap.pc_id, self.data(), ap.nonce, ah.nonce, ah.mac);
  if (!SendFramed(c, nlp::kAuthHeadset, &ah, sizeof ah) || !read(nlp::kAuthConfirm, sizeof(nlp::AuthConfirm))) return false;
  uint8_t mac[32];
  nla::Proof(key.data(), 32, "nlp-pc", ap.pc_id, self.data(), ap.nonce, ah.nonce, mac);
  if (!nla::Equal(mac, buf, 32)) {
    Log("stream: " + ip + " failed the pairing check");
    return false;
  }
  pc_ = pc;
  return true;
}

bool StreamNet::Send(uint8_t type, const void* data, size_t size) {
  std::lock_guard<std::mutex> g(send_mu_);
  SOCKET c = client_;
  if (c == INVALID_SOCKET) return false;
  if (SendFramed(c, type, data, size)) return true;
  shutdown(c, SD_BOTH);   // the receive loop notices and cleans up
  return false;
}

}  // namespace nlr
