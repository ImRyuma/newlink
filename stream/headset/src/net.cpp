#include "net.h"
#include "pairing.h"
#include "priority.h"
#include "../../src/nl_auth.h"

#include <android/log.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstring>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "NewLink", __VA_ARGS__)

static bool RecvAll(int s, void* buf, size_t n) {
  uint8_t* p = static_cast<uint8_t*>(buf);
  while (n) {
    ssize_t r = recv(s, p, n, 0);
    if (r <= 0) return false;
    p += r;
    n -= size_t(r);
  }
  return true;
}

static bool SendRaw(int s, uint8_t type, const void* data, uint32_t size) {
  uint8_t m[5 + 128];
  if (size > 128) return false;
  m[0] = type;
  std::memcpy(m + 1, &size, 4);
  std::memcpy(m + 5, data, size);
  return send(s, m, 5 + size, MSG_NOSIGNAL) == ssize_t(5 + size);
}

void Net::Start(const std::string& device_name, Handler on_message, std::function<void(bool)> on_connection) {
  name_ = device_name;
  on_message_ = std::move(on_message);
  on_connection_ = std::move(on_connection);
  run_ = true;
  announce_thread_ = std::thread(&Net::AnnounceLoop, this);
  serve_thread_ = std::thread(&Net::ServeLoop, this);
}

void Net::Stop() {
  run_ = false;
  int l = listen_.exchange(-1), c = client_.exchange(-1);
  if (l >= 0) { shutdown(l, SHUT_RDWR); close(l); }
  if (c >= 0) { shutdown(c, SHUT_RDWR); close(c); }
  if (announce_thread_.joinable()) announce_thread_.join();
  if (serve_thread_.joinable()) serve_thread_.join();
}

void Net::AnnounceLoop() {
  int s = socket(AF_INET, SOCK_DGRAM, 0);
  int one = 1;
  setsockopt(s, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);
  sockaddr_in to{};
  to.sin_family = AF_INET;
  to.sin_port = htons(nlp::kDiscoveryPort);
  to.sin_addr.s_addr = INADDR_BROADCAST;
  nlp::Announce a{};
  a.magic = nlp::kMagic;
  a.version = nlp::kVersion;
  a.tcp_port = nlp::kTcpPort;
  std::strncpy(a.name, name_.c_str(), sizeof a.name - 1);
  const Pairing::Id id = SharedPairing().headset_id();
  std::memcpy(a.headset_id, id.data(), 16);
  while (run_) {
    if (client_ < 0) sendto(s, &a, sizeof a, 0, reinterpret_cast<sockaddr*>(&to), sizeof to);
    for (int i = 0; i < 10 && run_; i++) std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  close(s);
}

void Net::ServeLoop() {
  RaiseThreadPriority("network");
  int l = socket(AF_INET, SOCK_STREAM, 0);
  int one = 1;
  setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(nlp::kTcpPort);
  addr.sin_addr.s_addr = INADDR_ANY;
  if (bind(l, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 || listen(l, 1) != 0) {
    LOGI("cannot listen on TCP %d", nlp::kTcpPort);
    close(l);
    return;
  }
  listen_ = l;
  std::vector<uint8_t> buf;
  while (run_) {
    sockaddr_in peer{};
    socklen_t len = sizeof peer;
    int c = accept(l, reinterpret_cast<sockaddr*>(&peer), &len);
    if (c < 0) continue;
    setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    int rcv = 4 << 20;
    setsockopt(c, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof rcv);
    timeval tv{0, 200000};  // a stalled PC must not block the render thread for long
    setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    char ip[32];
    inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof ip);
    if (!Authenticate(c, ip)) {
      close(c);
      continue;
    }
    LOGI("PC connected from %s", ip);
    client_ = c;
    if (on_connection_) on_connection_(true);
    uint32_t removals = SharedPairing().removals();
    for (;;) {
      if (SharedPairing().removals() != removals) {   // a key went (control.cpp): still this PC's?
        removals = SharedPairing().removals();
        if (!SharedPairing().Find(pc_, nullptr)) {
          LOGI("stream: the PC forgot this headset, stream closed");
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
    LOGI("PC disconnected");
    {
      std::lock_guard<std::mutex> g(send_mu_);
      if (client_.exchange(-1) >= 0) close(c);
    }
    if (on_connection_) on_connection_(false);
  }
}

// nl_protocol.h kAuthPc / kAuthHeadset / kAuthConfirm: the PC must know the key this headset shares with it.
bool Net::Authenticate(int c, const char* ip) {
  timeval tv{5, 0};
  setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  uint8_t head[5], buf[128];
  uint32_t n = 0;
  auto read = [&](uint8_t want, size_t size) {
    if (!RecvAll(c, head, 5)) return false;
    std::memcpy(&n, head + 1, 4);
    if (head[0] != want || n < size || n > sizeof buf) return false;
    return RecvAll(c, buf, n);
  };
  if (!read(nlp::kAuthPc, sizeof(nlp::AuthPc))) {
    LOGI("stream: %s did not prove it is paired (NewLink on the PC too old?)", ip);
    return false;
  }
  nlp::AuthPc ap;
  std::memcpy(&ap, buf, sizeof ap);
  Pairing::Id pc;
  std::memcpy(pc.data(), ap.pc_id, 16);
  const Pairing::Id hs = SharedPairing().headset_id();
  Pairing::Key key;
  nlp::AuthHeadset ah{};
  std::memcpy(ah.headset_id, hs.data(), 16);
  Pairing::Random(ah.nonce, 16);
  if (!SharedPairing().Find(pc, &key)) {
    ah.result = nlp::kAuthUnknownPc;
    SendRaw(c, nlp::kAuthHeadset, &ah, sizeof ah);
    LOGI("stream: %s is not paired with this headset", ip);
    return false;
  }
  ah.result = nlp::kAuthOk;
  nla::Proof(key.data(), 32, "nlp-hs", ap.pc_id, hs.data(), ap.nonce, ah.nonce, ah.mac);
  if (!SendRaw(c, nlp::kAuthHeadset, &ah, sizeof ah) || !read(nlp::kAuthConfirm, sizeof(nlp::AuthConfirm))) return false;
  uint8_t mac[32];
  nla::Proof(key.data(), 32, "nlp-pc", ap.pc_id, hs.data(), ap.nonce, ah.nonce, mac);
  if (!nla::Equal(mac, buf, 32)) {
    LOGI("stream: %s failed the pairing check", ip);
    return false;
  }
  tv = timeval{0, 0};
  setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  pc_ = pc;
  return true;
}

bool Net::Send(uint8_t type, const void* data, size_t size) {
  std::lock_guard<std::mutex> g(send_mu_);
  int c = client_;
  if (c < 0) return false;
  uint8_t head[5];
  head[0] = type;
  uint32_t n = uint32_t(size);
  std::memcpy(head + 1, &n, 4);
  iovec v[2] = {{head, 5}, {const_cast<void*>(data), size}};
  msghdr m{};
  m.msg_iov = v;
  m.msg_iovlen = 2;
  size_t total = 5 + size, done = 0;
  while (done < total) {
    ssize_t r = sendmsg(c, &m, MSG_NOSIGNAL);
    if (r <= 0) {
      shutdown(c, SHUT_RDWR);  // the receive loop notices and cleans up
      return false;
    }
    done += size_t(r);
    // Advance the iovecs past what was sent (rare: messages are small).
    size_t k = size_t(r);
    while (m.msg_iovlen && k >= m.msg_iov[0].iov_len) { k -= m.msg_iov[0].iov_len; m.msg_iov++; m.msg_iovlen--; }
    if (m.msg_iovlen) { m.msg_iov[0].iov_base = static_cast<uint8_t*>(m.msg_iov[0].iov_base) + k; m.msg_iov[0].iov_len -= k; }
  }
  return true;
}
