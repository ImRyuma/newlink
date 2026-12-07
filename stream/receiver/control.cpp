// SPDX-License-Identifier: GPL-3.0-or-later
#include "control.h"

#include "../src/nl_auth.h"

#include <cstdio>
#include <cstring>

namespace nlr {
namespace {

int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

constexpr int64_t kForgetMs = 5000;   // a PC not heard for 5 s leaves the list

}  // namespace

void Control::Start(Pairing* pairing, const std::string& name, LogFn log) {
  pairing_ = pairing;
  name_ = name;
  log_ = std::move(log);
  self_ = pairing_->id();
  // Last PC used: id (16 bytes) then its name.
  if (FILE* f = pairing_->OpenFile("last_pc", L"rb")) {
    char n[64] = {};
    if (std::fread(last_id_.data(), 1, 16, f) == 16) {
      const size_t len = std::fread(n, 1, sizeof n - 1, f);
      last_name_.assign(n, len);
      has_last_ = true;
    }
    std::fclose(f);
  }
  if (has_last_) {
    wanting_ = true;   // reconnect to it as soon as it is heard
    wanted_ = last_id_;
  }
  run_ = true;
  udp_thread_ = std::thread(&Control::UdpLoop, this);
  tcp_thread_ = std::thread(&Control::TcpLoop, this);
}

void Control::Stop() {
  run_ = false;
  SOCKET u = udp_.exchange(INVALID_SOCKET), l = listen_.exchange(INVALID_SOCKET);
  if (u != INVALID_SOCKET) closesocket(u);
  if (l != INVALID_SOCKET) closesocket(l);
  {
    std::lock_guard<std::mutex> g(mu_);
    if (client_ != INVALID_SOCKET) shutdown(client_, SD_BOTH);
  }
  if (udp_thread_.joinable()) udp_thread_.join();
  if (tcp_thread_.joinable()) tcp_thread_.join();
}

void Control::SaveLast() {   // under mu_
  FILE* f = pairing_->OpenFile("last_pc", L"wb");
  if (!f) return;
  std::fwrite(last_id_.data(), 1, 16, f);
  std::fwrite(last_name_.data(), 1, last_name_.size(), f);
  std::fclose(f);
}

Control::Snapshot Control::Get() {
  std::lock_guard<std::mutex> g(mu_);
  Snapshot s;
  const int64_t now = NowMs();
  for (auto& p : pcs_)
    if (now - p.last_seen_ms <= kForgetMs) s.pcs.push_back(p);
  s.has_last = has_last_;
  s.last_name = last_name_;
  s.wanting = wanting_;
  s.wanted = wanted_;
  s.wanted_last = has_last_ && wanted_ == last_id_;
  s.connected = client_ != INVALID_SOCKET && authed_;
  s.connected_name = connected_name_;
  s.pairing = client_ != INVALID_SOCKET && !authed_ && !code_.empty();
  if (s.pairing) {
    s.pairing_code = code_;
    s.pairing_wrong = wrong_;
  }
  s.flags = flags_;
  s.session = session_;
  s.launch_target = launch_target_;
  s.launch_result = launch_result_;
  return s;
}

void Control::Choose(const Id& id) {
  std::lock_guard<std::mutex> g(mu_);
  if (client_ != INVALID_SOCKET && wanting_ && wanted_ == id) return;
  if (client_ != INVALID_SOCKET) shutdown(client_, SD_BOTH);
  wanting_ = true;
  wanted_ = id;
}

bool Control::SendLocked(uint8_t type, const void* data, size_t size) {
  return client_ != INVALID_SOCKET && SendFramed(client_, type, data, size);
}

void Control::SetCapabilities(const nlc::Capabilities& c) {
  std::lock_guard<std::mutex> g(mu_);
  caps_ = c;
  have_caps_ = true;
  if (authed_) SendLocked(nlc::kCapabilities, &caps_, sizeof caps_);
}

void Control::SendTelemetry(const nlc::Telemetry& t) {
  std::lock_guard<std::mutex> g(mu_);
  if (authed_) SendLocked(nlc::kTelemetry, &t, sizeof t);
}

bool Control::Launch(uint32_t target) {
  std::lock_guard<std::mutex> g(mu_);
  nlc::Launch l{target};
  if (!authed_ || !SendLocked(nlc::kLaunch, &l, sizeof l)) return false;
  launch_target_ = int(target);
  launch_result_ = -1;
  return true;
}

void Control::UdpLoop() {
  SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  BOOL one = TRUE;
  setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&one), sizeof one);
  SetTimeouts(s, 200, 200);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(nlc::kPcAnnouncePort);
  addr.sin_addr.s_addr = INADDR_ANY;
  if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
    Log("control: cannot listen on UDP " + std::to_string(nlc::kPcAnnouncePort) +
        " (is another NewLink receiver running?)");
    closesocket(s);
    return;
  }
  udp_ = s;
  int64_t last_request = 0, last_keepalive = 0;
  while (run_) {
    nlc::PcAnnounce a;
    sockaddr_in from{};
    int fl = sizeof from;
    const int n = recvfrom(s, reinterpret_cast<char*>(&a), sizeof a, 0, reinterpret_cast<sockaddr*>(&from), &fl);
    const int64_t now = NowMs();
    std::lock_guard<std::mutex> g(mu_);
    if (client_ != INVALID_SOCKET && now - last_keepalive > 2000) {
      last_keepalive = now;
      SendLocked(nlc::kKeepAlive, nullptr, 0);
    }
    if (n < int(sizeof a) || a.magic != nlc::kPcMagic || a.version != nlc::kVersion) continue;
    Id id;
    std::memcpy(id.data(), a.pc_id, 16);
    Pc* pc = nullptr;
    for (auto& p : pcs_)
      if (p.id == id) pc = &p;
    if (!pc) {
      pcs_.push_back({});
      pc = &pcs_.back();
      pc->id = id;
    }
    char ip[32] = "";
    inet_ntop(AF_INET, &from.sin_addr, ip, sizeof ip);
    pc->name = FixedString(a.name, sizeof a.name);
    pc->address = ip;
    pc->flags = a.flags;
    pc->last_seen_ms = now;
    if (wanting_ && id == wanted_ && client_ == INVALID_SOCKET && now - last_request > 1000) {
      last_request = now;
      nlc::ConnectRequest r{};
      r.magic = nlc::kHeadsetMagic;
      r.version = nlc::kVersion;
      r.control_port = nlc::kControlPort;
      std::memcpy(r.pc_id, id.data(), 16);
      std::memcpy(r.headset_id, self_.data(), 16);
      std::strncpy(r.name, name_.c_str(), sizeof r.name - 1);
      sendto(s, reinterpret_cast<const char*>(&r), sizeof r, 0, reinterpret_cast<sockaddr*>(&from), fl);
    }
  }
}

void Control::TcpLoop() {
  SOCKET l = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(nlc::kControlPort);
  addr.sin_addr.s_addr = INADDR_ANY;
  if (bind(l, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 || listen(l, 2) != 0) {
    Log("control: cannot listen on TCP " + std::to_string(nlc::kControlPort));
    closesocket(l);
    return;
  }
  listen_ = l;
  while (run_) {
    SOCKET c = accept(l, nullptr, nullptr);
    if (c == INVALID_SOCKET) continue;
    Serve(c);
    closesocket(c);
  }
}

void Control::Serve(SOCKET c) {
  BOOL one = TRUE;
  setsockopt(c, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
  SetTimeouts(c, 10000, 10000);   // the PC sends a keep-alive every 2 s
  uint8_t head[5];
  nlc::Hello h;
  uint32_t n = 0;
  if (!RecvAll(c, head, 5)) return;
  std::memcpy(&n, head + 1, 4);
  if (head[0] != nlc::kHello || n < sizeof h || n > nlc::kMaxPayload) return;
  std::vector<uint8_t> buf(n);
  if (!RecvAll(c, buf.data(), n)) return;
  std::memcpy(&h, buf.data(), sizeof h);
  Id id;
  std::memcpy(id.data(), h.pc_id, 16);
  {
    std::lock_guard<std::mutex> g(mu_);
    if (!wanting_ || id != wanted_ || client_ != INVALID_SOCKET) {
      Log("control: refused a PC that was not asked for");
      return;
    }
    client_ = c;
    authed_ = false;
    code_.clear();
    pc_id_ = id;
    connected_name_ = FixedString(h.name, sizeof h.name);
    flags_ = h.flags;
    launch_target_ = 0;
    launch_result_ = -1;
  }
  Log("control: connected to " + connected_name_ + ", checking the pairing");
  for (;;) {
    if (!RecvAll(c, head, 5)) break;
    std::memcpy(&n, head + 1, 4);
    if (n > nlc::kMaxPayload) break;
    buf.resize(n);
    if (n && !RecvAll(c, buf.data(), n)) break;
    std::lock_guard<std::mutex> g(mu_);
    if (head[0] >= nlc::kAuth && head[0] <= nlc::kPairResult) {
      if (!OnSecurity(head[0], buf.data(), n)) break;
    } else if (head[0] == nlc::kStatus && n >= sizeof(nlc::Status)) {
      std::memcpy(&flags_, buf.data(), 4);
    } else if (head[0] == nlc::kLaunchResult && n >= sizeof(nlc::LaunchResult)) {
      nlc::LaunchResult r;
      std::memcpy(&r, buf.data(), sizeof r);
      if (int(r.target) == launch_target_) launch_result_ = int(r.result);
    }
  }
  std::lock_guard<std::mutex> g(mu_);
  client_ = INVALID_SOCKET;
  authed_ = false;
  code_.clear();
  Log("control: disconnected from " + connected_name_);
}

void Control::NewCode() {   // under mu_
  uint32_t v;
  do Pairing::Random(reinterpret_cast<uint8_t*>(&v), sizeof v);
  while (v >= 4294000000u);   // a multiple of 10^6: every code equally likely
  char s[8];
  std::snprintf(s, sizeof s, "%06u", v % 1000000u);
  code_ = s;
  tries_ = 3;
  wrong_ = false;
  Pairing::Random(hs_nonce_, 16);
}

void Control::Authorized() {   // under mu_
  authed_ = true;
  session_++;
  code_.clear();
  if (!has_last_ || last_id_ != pc_id_ || last_name_ != connected_name_) {
    has_last_ = true;
    last_id_ = pc_id_;
    last_name_ = connected_name_;
    SaveLast();
  }
  if (have_caps_) SendLocked(nlc::kCapabilities, &caps_, sizeof caps_);
  Log("control: " + connected_name_ + " is paired");
}

// The same exchanges as the headset app (stream/headset/src/control.cpp), nl_auth.h computes the proofs.
bool Control::OnSecurity(uint8_t type, const uint8_t* data, size_t n) {
  Pairing::Key key;
  if (type == nlc::kAuth && n >= sizeof(nlc::Auth)) {
    std::memcpy(pc_nonce_, data, 16);
    Pairing::Random(hs_nonce_, 16);
    nlc::AuthReply r{};
    std::memcpy(r.nonce, hs_nonce_, 16);
    if (pairing_->Find(pc_id_, &key)) {
      r.result = nlc::kAuthOk;
      nla::Proof(key.data(), 32, "nlc-hs", pc_id_.data(), self_.data(), pc_nonce_, hs_nonce_, r.mac);
    } else {
      r.result = nlc::kAuthUnknownPc;
      Log("control: " + connected_name_ + " thinks it is paired, this receiver does not know it");
    }
    return SendLocked(nlc::kAuthReply, &r, sizeof r);
  }
  if (type == nlc::kAuthConfirm && n >= sizeof(nlc::AuthConfirm)) {
    uint8_t mac[32];
    if (!pairing_->Find(pc_id_, &key)) return false;
    nla::Proof(key.data(), 32, "nlc-pc", pc_id_.data(), self_.data(), pc_nonce_, hs_nonce_, mac);
    if (!nla::Equal(mac, data, 32)) {
      Log("control: " + connected_name_ + " failed the pairing check");
      return false;
    }
    Authorized();
    return true;
  }
  if (type == nlc::kPairStart && n >= sizeof(nlc::PairStart)) {
    if (authed_) return true;
    if (pairing_->Find(pc_id_, nullptr)) {   // forgotten on the PC: the old key goes
      pairing_->Remove(pc_id_);
      Log("control: " + connected_name_ + " forgot this receiver, its key is removed");
    }
    std::memcpy(pc_nonce_, data, 16);
    NewCode();
    nlc::PairChallenge c{};
    std::memcpy(c.nonce, hs_nonce_, 16);
    c.tries = uint32_t(tries_);
    return SendLocked(nlc::kPairChallenge, &c, sizeof c);
  }
  if (type == nlc::kPairConfirm && n >= sizeof(nlc::PairConfirm)) {
    if (code_.empty()) return true;
    nlc::PairConfirm pc;
    std::memcpy(&pc, data, sizeof pc);
    const uint8_t* code = reinterpret_cast<const uint8_t*>(code_.data());
    uint8_t mac[32];
    nla::Proof(code, code_.size(), "pair-pc", pc_id_.data(), self_.data(), pc_nonce_, hs_nonce_, mac);
    nlc::PairResult r{};
    if (nla::Equal(mac, pc.mac, 32)) {
      uint8_t mask[32];
      nla::Proof(code, code_.size(), "pair-mask", pc_id_.data(), self_.data(), pc_nonce_, hs_nonce_, mask);
      for (int i = 0; i < 32; i++) key[size_t(i)] = pc.masked_key[i] ^ mask[i];
      pairing_->Store(pc_id_, key, connected_name_);
      r.result = nlc::kPaired;
      nla::Proof(key.data(), 32, "pair-hs", pc_id_.data(), self_.data(), pc_nonce_, hs_nonce_, r.mac);
      if (!SendLocked(nlc::kPairResult, &r, sizeof r)) return false;
      Authorized();
      return true;
    }
    if (--tries_ > 0) {
      wrong_ = true;
      r.result = nlc::kWrongCode;
      r.tries = uint32_t(tries_);
      return SendLocked(nlc::kPairResult, &r, sizeof r);
    }
    NewCode();   // three wrong codes: another one
    wrong_ = true;
    r.result = nlc::kNewCode;
    if (!SendLocked(nlc::kPairResult, &r, sizeof r)) return false;
    nlc::PairChallenge c{};
    std::memcpy(c.nonce, hs_nonce_, 16);
    c.tries = uint32_t(tries_);
    return SendLocked(nlc::kPairChallenge, &c, sizeof c);
  }
  return true;   // too short or not for this side: ignored
}

}  // namespace nlr
