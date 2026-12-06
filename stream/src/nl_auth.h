// Pairing and authentication shared by the PC (driver_newlink, newlink_desktop) and the NewLink headset app:
// SHA-256 and HMAC-SHA256 (FIPS 180-4, RFC 2104), and the messages both sides compute. The PC app does the same with
// Node's crypto (src/service/headset-control.js, src/service/headset-pairing.js); tests check that both agree.
//
// A PC and a headset share a 32-byte key once they are paired: the headset shows a 6-digit code, the user types it in
// the NewLink PC app, and the PC sends the key masked with a value only the code gives (nl_control.h, kPairConfirm).
// Every later connection, on the control channel and on the stream, proves on both sides that it knows the key with
// HMAC challenges over fresh random nonces: no other headset gets the PC's picture, and no other PC gets the headset's
// tracking and microphone. The stream itself is not encrypted (it stays on the local network).
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace nla {

constexpr size_t kKeySize = 32, kNonceSize = 16, kIdSize = 16, kMacSize = 32;

class Sha256 {
 public:
  Sha256() { Reset(); }
  void Reset() {
    static const uint32_t init[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                     0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    std::memcpy(h_, init, sizeof h_);
    len_ = 0;
    used_ = 0;
  }
  void Update(const void* data, size_t n) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    len_ += uint64_t(n);
    while (n) {
      size_t k = 64 - used_ < n ? 64 - used_ : n;
      std::memcpy(buf_ + used_, p, k);
      used_ += k;
      p += k;
      n -= k;
      if (used_ == 64) { Block(buf_); used_ = 0; }
    }
  }
  void Final(uint8_t out[32]) {
    const uint64_t bits = len_ * 8;
    const uint8_t one = 0x80, zero = 0;
    Update(&one, 1);
    while (used_ != 56) Update(&zero, 1);
    uint8_t l[8];
    for (int i = 0; i < 8; i++) l[i] = uint8_t(bits >> (56 - 8 * i));
    Update(l, 8);
    for (int i = 0; i < 8; i++)
      for (int j = 0; j < 4; j++) out[4 * i + j] = uint8_t(h_[i] >> (24 - 8 * j));
  }

 private:
  static uint32_t R(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
  void Block(const uint8_t* b) {
    static const uint32_t k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
      w[i] = uint32_t(b[4 * i]) << 24 | uint32_t(b[4 * i + 1]) << 16 | uint32_t(b[4 * i + 2]) << 8 | b[4 * i + 3];
    for (int i = 16; i < 64; i++) {
      uint32_t s0 = R(w[i - 15], 7) ^ R(w[i - 15], 18) ^ (w[i - 15] >> 3);
      uint32_t s1 = R(w[i - 2], 17) ^ R(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h_[0], bb = h_[1], c = h_[2], d = h_[3], e = h_[4], f = h_[5], g = h_[6], h = h_[7];
    for (int i = 0; i < 64; i++) {
      uint32_t t1 = h + (R(e, 6) ^ R(e, 11) ^ R(e, 25)) + ((e & f) ^ (~e & g)) + k[i] + w[i];
      uint32_t t2 = (R(a, 2) ^ R(a, 13) ^ R(a, 22)) + ((a & bb) ^ (a & c) ^ (bb & c));
      h = g; g = f; f = e; e = d + t1; d = c; c = bb; bb = a; a = t1 + t2;
    }
    h_[0] += a; h_[1] += bb; h_[2] += c; h_[3] += d; h_[4] += e; h_[5] += f; h_[6] += g; h_[7] += h;
  }
  uint32_t h_[8];
  uint64_t len_;
  uint8_t buf_[64];
  size_t used_;
};

// HMAC-SHA256 over the concatenation of up to four parts.
struct Part { const void* data; size_t size; };
inline void Hmac(const void* key, size_t key_size, const Part* parts, size_t count, uint8_t out[32]) {
  uint8_t k[64] = {};
  if (key_size > 64) { Sha256 s; s.Update(key, key_size); s.Final(k); }
  else std::memcpy(k, key, key_size);
  uint8_t pad[64];
  Sha256 in;
  for (int i = 0; i < 64; i++) pad[i] = k[i] ^ 0x36;
  in.Update(pad, 64);
  for (size_t i = 0; i < count; i++) in.Update(parts[i].data, parts[i].size);
  uint8_t inner[32];
  in.Final(inner);
  Sha256 outer;
  for (int i = 0; i < 64; i++) pad[i] = k[i] ^ 0x5c;
  outer.Update(pad, 64);
  outer.Update(inner, 32);
  outer.Final(out);
}

inline bool Equal(const uint8_t* a, const uint8_t* b, size_t n) {   // constant time
  uint8_t d = 0;
  for (size_t i = 0; i < n; i++) d |= uint8_t(a[i] ^ b[i]);
  return d == 0;
}

// The MAC one side sends to prove it knows `key`: HMAC(key, label | pc_id | headset_id | pc_nonce | headset_nonce).
// The labels tell apart the two channels and the two directions, so that no answer can be sent back as another.
inline void Proof(const uint8_t* key, size_t key_size, const char* label, const uint8_t pc_id[16],
                  const uint8_t headset_id[16], const uint8_t pc_nonce[16], const uint8_t headset_nonce[16],
                  uint8_t out[32]) {
  const uint8_t* l = reinterpret_cast<const uint8_t*>(label);
  uint8_t ids[64];
  std::memcpy(ids, pc_id, 16);
  std::memcpy(ids + 16, headset_id, 16);
  std::memcpy(ids + 32, pc_nonce, 16);
  std::memcpy(ids + 48, headset_nonce, 16);
  Part parts[2] = {{l, std::strlen(label)}, {ids, sizeof ids}};
  Hmac(key, key_size, parts, 2, out);
}

// Labels (ASCII). Control channel: "nlc-hs", "nlc-pc"; stream: "nlp-hs", "nlp-pc"; pairing with the code as the key:
// "pair-pc" (the PC proves the user typed the code the headset shows), "pair-mask" (the value the key is XORed with),
// then "pair-hs" with the new key (the headset confirms it has it).

}  // namespace nla
