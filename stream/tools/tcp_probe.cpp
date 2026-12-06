// tcp_probe: checks SampleTcp (src/tcp_info.h) on a local connection. 100 KB frames are written 90 times a second
// while the reader takes 4 MB/s (the queue must grow), then reads everything. While the reader's window is closed
// Windows counts more bytes out than were written, so the value then settles below its start: it must stay flat
// there, which RateController's floor absorbs.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>
#include <vector>

#include "../src/tcp_info.h"

#pragma comment(lib, "ws2_32.lib")

using namespace newlink;
using namespace std::chrono;

static int failures = 0;
static void Check(bool ok, const char* what) {
  std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) failures++;
}

int main() {
  WSADATA w;
  WSAStartup(MAKEWORD(2, 2), &w);
  SOCKET l = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
  bind(l, reinterpret_cast<sockaddr*>(&a), sizeof a);
  int len = sizeof a;
  getsockname(l, reinterpret_cast<sockaddr*>(&a), &len);
  listen(l, 1);
  std::atomic<int> rate{4 << 20};   // bytes per second the reader takes
  std::atomic<bool> stop{false};
  std::thread reader([&] {
    SOCKET c = accept(l, nullptr, nullptr);
    int rcv = 64 << 10;
    setsockopt(c, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcv), sizeof rcv);
    std::vector<char> buf(16 << 10);
    while (!stop) {
      const int r = recv(c, buf.data(), int(buf.size()), 0);
      if (r <= 0) break;
      std::this_thread::sleep_for(microseconds(int64_t(r) * 1000000 / rate));
    }
    closesocket(c);
  });
  SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  int sndbuf = 4 << 20;
  setsockopt(s, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&sndbuf), sizeof sndbuf);
  connect(s, reinterpret_cast<sockaddr*>(&a), sizeof a);
  std::vector<char> frame(100 << 10, 'x');
  uint64_t written = 0;
  int64_t first = 0, slow_end = 0, fast_min = INT64_MAX, fast_max = INT64_MIN;
  bool ok = true;
  for (int f = 0; f < 360; f++) {
    if (f == 180) rate = 1 << 30;   // the reader catches up
    const TcpSample q = SampleTcp(uintptr_t(s), written);
    ok = ok && q.ok;
    if (f == 1) first = q.unacked;
    if (f == 179) slow_end = q.unacked;
    if (f > 300) { fast_min = std::min(fast_min, q.unacked); fast_max = std::max(fast_max, q.unacked); }
    if (f % 30 == 0) {
      DWORD v = 0, n = 0;
      TCP_INFO_v0 i{};
      WSAIoctl(s, SIO_TCP_INFO, &v, sizeof v, &i, sizeof i, &n, nullptr, nullptr);
      std::printf("      frame %3d: %8lld on their way (written %9llu, out %9llu, in flight %7lu, retrans %lu, window %lu)\n", f,
                  (long long)q.unacked, (unsigned long long)written, (unsigned long long)i.BytesOut, i.BytesInFlight,
                  i.BytesRetrans, i.SndWnd);
    }
    if (send(s, frame.data(), int(frame.size()), 0) != int(frame.size())) { std::printf("send failed\n"); return 1; }
    written += frame.size();
    std::this_thread::sleep_for(microseconds(11111));
  }
  Check(ok, "TCP_INFO is available");
  Check(slow_end > first + (1 << 20), "the queue grows while the reader is slow");
  Check(fast_max < first + (200 << 10) && fast_max - fast_min < (200 << 10), "once it reads again, nothing waits and the value stays flat");
  stop = true;
  shutdown(s, SD_BOTH);
  closesocket(s);
  reader.join();
  closesocket(l);
  std::printf(failures ? "%d failed\n" : "all passed\n", failures);
  return failures ? 1 : 0;
}
