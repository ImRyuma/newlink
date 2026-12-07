// Small Winsock helpers shared by the receiver's control channel and stream.
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <winsock2.h>
#include <ws2tcpip.h>

#include <cstdint>
#include <cstring>
#include <functional>
#include <string>

namespace nlr {

using LogFn = std::function<void(const std::string&)>;

inline bool RecvAll(SOCKET s, void* buf, size_t n) {
  char* p = static_cast<char*>(buf);
  while (n) {
    int r = recv(s, p, int(n > 1u << 30 ? 1u << 30 : n), 0);
    if (r <= 0) return false;
    p += r;
    n -= size_t(r);
  }
  return true;
}

// One framed message: [u8 type][u32 size][payload].
inline bool SendFramed(SOCKET s, uint8_t type, const void* data, size_t size) {
  uint8_t head[5];
  head[0] = type;
  const uint32_t n = uint32_t(size);
  std::memcpy(head + 1, &n, 4);
  WSABUF b[2] = {{5, reinterpret_cast<char*>(head)}, {ULONG(size), static_cast<char*>(const_cast<void*>(data))}};
  DWORD sent = 0;
  if (WSASend(s, b, size ? 2 : 1, &sent, 0, nullptr, nullptr) != 0) return false;
  if (sent == 5 + size) return true;
  // Partial send (a timeout): the rest of the payload, else the stream is out of step.
  size_t done = sent;
  while (done < 5 + size) {
    const char* p = done < 5 ? reinterpret_cast<char*>(head) + done : static_cast<const char*>(data) + (done - 5);
    const int len = int(done < 5 ? 5 - done : 5 + size - done);
    const int r = send(s, p, len, 0);
    if (r <= 0) return false;
    done += size_t(r);
  }
  return true;
}

inline void SetTimeouts(SOCKET s, DWORD recv_ms, DWORD send_ms) {
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&recv_ms), sizeof recv_ms);
  setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&send_ms), sizeof send_ms);
}

inline std::string FixedString(const char* s, size_t n) { return std::string(s, strnlen(s, n)); }

}  // namespace nlr
