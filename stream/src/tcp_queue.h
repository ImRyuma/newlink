// How much of what was written to a TCP connection has not reached the peer yet. Data waiting in the socket's send
// buffer, in flight or queued in the Wi-Fi access point all count: when the network carries less than the video
// bitrate, this grows by the difference. Filled by SampleTcp (tcp_info.h); used by RateController (driver/rate_control.h).
#pragma once
#include <cstdint>

namespace newlink {

struct TcpSample {
  bool ok = false;
  // Bytes written but not acknowledged yet. Windows may count retransmitted bytes in BytesOut, which moves this by a
  // constant after each loss: RateController only compares it with its own recent minimum.
  int64_t unacked = 0;
  uint64_t written = 0;   // bytes handed to send() on this connection so far
  uint32_t rtt_us = 0, min_rtt_us = 0;
};

}  // namespace newlink
