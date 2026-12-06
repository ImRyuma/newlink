#include "control.h"

#include "../../src/nl_auth.h"

#include <android/log.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "NewLink", __VA_ARGS__)

namespace {

int64_t NowNs() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return int64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

bool RecvAll(int s, void* buf, size_t n) {
  uint8_t* p = static_cast<uint8_t*>(buf);
  while (n) {
    ssize_t r = recv(s, p, n, 0);
    if (r <= 0) return false;
    p += r;
    n -= size_t(r);
  }
  return true;
}

std::string FixedString(const char* s, size_t n) { return std::string(s, strnlen(s, n)); }

constexpr int64_t kForgetNs = 5000000000;   // a PC not heard for 5 s leaves the list

}  // namespace

void Control::Start(const std::string& files_dir, const std::string& headset_name) {
  dir_ = files_dir;
  name_ = headset_name;
  // Headset identifier (created once) and the paired PCs.
  SharedPairing().Init(dir_);
  headset_id_ = SharedPairing().headset_id();
  // Last PC used: id (16 bytes) then its name.
  FILE* f;
  if ((f = std::fopen((dir_ + "/last_pc").c_str(), "rb"))) {
    char name[64] = {};
    if (std::fread(last_id_.data(), 1, 16, f) == 16) {
      size_t n = std::fread(name, 1, sizeof name - 1, f);
      last_name_.assign(name, n);
      has_last_ = true;
    }
    std::fclose(f);
  }
  if (has_last_) {
    wanting_ = true;    // reconnect to it as soon as it is heard
    wanted_ = last_id_;
    LOGI("control: reconnecting to the last PC (%s)", last_name_.c_str());
  }
  run_ = true;
  udp_thread_ = std::thread(&Control::UdpLoop, this);
  tcp_thread_ = std::thread(&Control::TcpLoop, this);
}

void Control::Stop() {
  run_ = false;
  int u = udp_.exchange(-1), l = listen_.exchange(-1);
  if (u >= 0) { shutdown(u, SHUT_RDWR); close(u); }
  if (l >= 0) { shutdown(l, SHUT_RDWR); close(l); }
  {
    std::lock_guard<std::mutex> g(mu_);
    if (client_ >= 0) shutdown(client_, SHUT_RDWR);
  }
  if (udp_thread_.joinable()) udp_thread_.join();
  if (tcp_thread_.joinable()) tcp_thread_.join();
}

void Control::SaveLast() {  // under mu_
  FILE* f = std::fopen((dir_ + "/last_pc").c_str(), "wb");
  if (!f) return;
  std::fwrite(last_id_.data(), 1, 16, f);
  std::fwrite(last_name_.data(), 1, last_name_.size(), f);
  std::fclose(f);
}

Control::Snapshot Control::Get() {
  std::lock_guard<std::mutex> g(mu_);
  Snapshot s;
  int64_t now = NowNs();
  for (auto& p : pcs_) {
    if (now - p.last_seen_ns > kForgetNs) continue;
    Pc c = p;
    c.last_used = has_last_ && p.id == last_id_;
    if (c.last_used) s.pcs.insert(s.pcs.begin(), c);
    else s.pcs.push_back(c);
  }
  s.has_last = has_last_;
  s.last_name = last_name_;
  s.wanting = wanting_;
  s.wanted.id = wanted_;
  for (auto& p : pcs_)
    if (p.id == wanted_) s.wanted = p;
  if (wanting_ && s.wanted.name.empty() && has_last_ && wanted_ == last_id_) s.wanted.name = last_name_;
  s.connected = client_ >= 0 && authed_;
  s.connected_name = connected_name_;
  s.pairing = client_ >= 0 && !authed_ && !code_.empty();
  if (s.pairing) {
    s.pairing_code = code_;
    s.pairing_pc = connected_name_;
    s.pairing_wrong = wrong_;
  }
  s.flags = flags_;
  s.launch_target = launch_target_;
  s.launch_result = launch_result_;
  s.launch_ns = launch_ns_;
  return s;
}

void Control::Choose(const Id& id) {
  std::lock_guard<std::mutex> g(mu_);
  if (client_ >= 0 && wanting_ && wanted_ == id) return;
  if (client_ >= 0) shutdown(client_, SHUT_RDWR);
  wanting_ = true;
  wanted_ = id;
}

void Control::ShowList() {
  std::lock_guard<std::mutex> g(mu_);
  wanting_ = false;
  if (client_ >= 0) shutdown(client_, SHUT_RDWR);
}

bool Control::SendLocked(uint8_t type, const void* data, size_t size) {
  if (client_ < 0) return false;
  uint8_t m[5 + 512];
  if (size > 512) return false;
  m[0] = type;
  uint32_t n = uint32_t(size);
  std::memcpy(m + 1, &n, 4);
  if (size) std::memcpy(m + 5, data, size);
  return send(client_, m, 5 + size, MSG_NOSIGNAL) == ssize_t(5 + size);
}

void Control::SetCapabilities(const nlc::Capabilities& c) {
  std::lock_guard<std::mutex> g(mu_);
  caps_ = c;
  have_caps_ = true;
  if (authed_) SendLocked(nlc::kCapabilities, &caps_, sizeof caps_);
}

void Control::SendTelemetry(const nlc::Telemetry& t, bool vr) {
  std::lock_guard<std::mutex> g(mu_);
  const auto now = std::chrono::steady_clock::now();
  if (vr) vr_telemetry_ = now;
  else if (now - vr_telemetry_ < std::chrono::seconds(3)) return;
  if (authed_) SendLocked(nlc::kTelemetry, &t, sizeof t);
}

bool Control::Launch(uint32_t target) {
  std::lock_guard<std::mutex> g(mu_);
  nlc::Launch l{target};
  if (!authed_ || !SendLocked(nlc::kLaunch, &l, sizeof l)) return false;
  launch_target_ = int(target);
  launch_result_ = -1;
  launch_ns_ = NowNs();
  LOGI("control: asked the PC to start target %u", target);
  return true;
}

void Control::UdpLoop() {
  int s = socket(AF_INET, SOCK_DGRAM, 0);
  int one = 1;
  setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  setsockopt(s, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);
  timeval tv{0, 200000};
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(nlc::kPcAnnouncePort);
  addr.sin_addr.s_addr = INADDR_ANY;
  if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
    LOGI("control: cannot listen on UDP %d", nlc::kPcAnnouncePort);
    close(s);
    return;
  }
  udp_ = s;
  int64_t last_request_ns = 0, last_keepalive_ns = 0;
  while (run_) {
    nlc::PcAnnounce a;
    sockaddr_in from{};
    socklen_t fl = sizeof from;
    ssize_t n = recvfrom(s, &a, sizeof a, 0, reinterpret_cast<sockaddr*>(&from), &fl);
    int64_t now = NowNs();
    std::lock_guard<std::mutex> g(mu_);
    if (client_ >= 0 && now - last_keepalive_ns > 2000000000) {
      last_keepalive_ns = now;
      SendLocked(nlc::kKeepAlive, nullptr, 0);
    }
    if (n < ssize_t(sizeof a) || a.magic != nlc::kPcMagic || a.version != nlc::kVersion) continue;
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
    pc->name = FixedString(a.name, sizeof a.name);
    pc->flags = a.flags;
    pc->last_seen_ns = now;
    if (wanting_ && id == wanted_ && client_ < 0 && now - last_request_ns > 1000000000) {
      last_request_ns = now;
      nlc::ConnectRequest r{};
      r.magic = nlc::kHeadsetMagic;
      r.version = nlc::kVersion;
      r.control_port = nlc::kControlPort;
      std::memcpy(r.pc_id, id.data(), 16);
      std::memcpy(r.headset_id, headset_id_.data(), 16);
      std::strncpy(r.name, name_.c_str(), sizeof r.name - 1);
      sendto(s, &r, sizeof r, 0, reinterpret_cast<sockaddr*>(&from), fl);
    }
  }
  close(s);
}

void Control::TcpLoop() {
  int l = socket(AF_INET, SOCK_STREAM, 0);
  int one = 1;
  setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(nlc::kControlPort);
  addr.sin_addr.s_addr = INADDR_ANY;
  if (bind(l, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 || listen(l, 2) != 0) {
    LOGI("control: cannot listen on TCP %d", nlc::kControlPort);
    close(l);
    return;
  }
  listen_ = l;
  while (run_) {
    int c = accept(l, nullptr, nullptr);
    if (c < 0) continue;
    Serve(c);
    close(c);
  }
}

void Control::Serve(int c) {
  int one = 1;
  setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  timeval tv{10, 0};   // the PC sends a keep-alive every 2 s
  setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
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
    if (!wanting_ || id != wanted_ || client_ >= 0) {
      LOGI("control: refused a PC that was not asked for");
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
  LOGI("control: connected to %s, checking the pairing", connected_name_.c_str());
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
      LOGI("control: target %u result %u", r.target, r.result);
    }
  }
  std::lock_guard<std::mutex> g(mu_);
  client_ = -1;
  authed_ = false;
  code_.clear();
  LOGI("control: disconnected from %s", connected_name_.c_str());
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
  LOGI("control: pairing with %s, code shown on the panel", connected_name_.c_str());
}

void Control::Authorized() {   // under mu_
  authed_ = true;
  code_.clear();
  if (!has_last_ || last_id_ != pc_id_ || last_name_ != connected_name_) {
    has_last_ = true;
    last_id_ = pc_id_;
    last_name_ = connected_name_;
    SaveLast();
  }
  if (have_caps_) SendLocked(nlc::kCapabilities, &caps_, sizeof caps_);
  LOGI("control: %s is paired", connected_name_.c_str());
}

bool Control::OnSecurity(uint8_t type, const uint8_t* data, size_t n) {
  Pairing::Key key;
  if (type == nlc::kAuth && n >= sizeof(nlc::Auth)) {
    std::memcpy(pc_nonce_, data, 16);
    Pairing::Random(hs_nonce_, 16);
    nlc::AuthReply r{};
    std::memcpy(r.nonce, hs_nonce_, 16);
    if (SharedPairing().Find(pc_id_, &key)) {
      r.result = nlc::kAuthOk;
      nla::Proof(key.data(), 32, "nlc-hs", pc_id_.data(), headset_id_.data(), pc_nonce_, hs_nonce_, r.mac);
    } else {
      r.result = nlc::kAuthUnknownPc;
      LOGI("control: %s thinks it is paired, this headset does not know it", connected_name_.c_str());
    }
    return SendLocked(nlc::kAuthReply, &r, sizeof r);
  }
  if (type == nlc::kAuthConfirm && n >= sizeof(nlc::AuthConfirm)) {
    uint8_t mac[32];
    if (!SharedPairing().Find(pc_id_, &key)) return false;
    nla::Proof(key.data(), 32, "nlc-pc", pc_id_.data(), headset_id_.data(), pc_nonce_, hs_nonce_, mac);
    if (!nla::Equal(mac, data, 32)) {
      LOGI("control: %s failed the pairing check", connected_name_.c_str());
      return false;
    }
    Authorized();
    return true;
  }
  if (type == nlc::kPairStart && n >= sizeof(nlc::PairStart)) {
    if (authed_) return true;
    // The PC asks for a code although this headset has its key: it was forgotten there ("Forget the headset"). The
    // key goes, which also closes a stream from that PC (net.cpp), so the code shows on the panel.
    if (SharedPairing().Find(pc_id_, nullptr)) {
      SharedPairing().Remove(pc_id_);
      LOGI("control: %s forgot this headset, its key is removed", connected_name_.c_str());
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
    nla::Proof(code, code_.size(), "pair-pc", pc_id_.data(), headset_id_.data(), pc_nonce_, hs_nonce_, mac);
    nlc::PairResult r{};
    if (nla::Equal(mac, pc.mac, 32)) {
      uint8_t mask[32];
      nla::Proof(code, code_.size(), "pair-mask", pc_id_.data(), headset_id_.data(), pc_nonce_, hs_nonce_, mask);
      for (int i = 0; i < 32; i++) key[size_t(i)] = pc.masked_key[i] ^ mask[i];
      SharedPairing().Store(pc_id_, key, connected_name_);
      r.result = nlc::kPaired;
      nla::Proof(key.data(), 32, "pair-hs", pc_id_.data(), headset_id_.data(), pc_nonce_, hs_nonce_, r.mac);
      if (!SendLocked(nlc::kPairResult, &r, sizeof r)) return false;
      Authorized();
      return true;
    }
    if (--tries_ > 0) {
      wrong_ = true;
      r.result = nlc::kWrongCode;
      r.tries = uint32_t(tries_);
      LOGI("control: wrong pairing code typed on %s", connected_name_.c_str());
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
