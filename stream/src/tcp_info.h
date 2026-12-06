// TcpSample (tcp_queue.h) from Windows' TCP_INFO (Windows 10 1703 and later). Include after winsock2.h.
#pragma once
#include <winsock2.h>
#include <mstcpip.h>

#include "tcp_queue.h"

namespace newlink {

// written: bytes handed to send() on this socket so far (each link counts them under its send lock).
inline TcpSample SampleTcp(uintptr_t sock, uint64_t written) {
  TcpSample out;
  out.written = written;
  DWORD version = 0, n = 0;
  TCP_INFO_v0 info{};
  if (WSAIoctl(SOCKET(sock), SIO_TCP_INFO, &version, sizeof version, &info, sizeof info, &n, nullptr, nullptr) != 0)
    return out;
  out.ok = true;
  out.unacked = int64_t(written) - int64_t(info.BytesOut) + int64_t(info.BytesInFlight);
  out.rtt_us = info.RttUs;
  out.min_rtt_us = info.MinRttUs;
  return out;
}

}  // namespace newlink
