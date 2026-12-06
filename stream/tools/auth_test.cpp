// Checks nl_auth.h: HMAC-SHA256 against RFC 4231 and prints nla::Proof for fixed inputs, which
// tests/headset-control.test.js expects from Node's crypto too (both sides of the pairing must agree).
// auth_test <pairing.txt> prints what the driver reads from a pairing file the PC app wrote.
// Build: stream/build.ps1 -Targets auth_test.
#include <cstdio>
#include <cstring>

#include "../src/newlink_link.h"
#include "../src/nl_auth.h"

static void Hex(const uint8_t* p, size_t n) {
  for (size_t i = 0; i < n; i++) std::printf("%02x", p[i]);
  std::printf("\n");
}

int main(int argc, char** argv) {
  if (argc > 1) {   // a pairing file written by the PC app: what the driver reads from it
    auto p = newlink::NewLinkLink::LoadPairing(argv[1]);
    std::printf("loaded %d pc ", p.loaded ? 1 : 0);
    Hex(p.pc_id, 16);
    for (auto& h : p.headsets) { std::printf("headset %s ", h.name.c_str()); Hex(h.id, 16); std::printf("key "); Hex(h.key, 32); }
    return 0;
  }
  // RFC 4231, test case 2.
  const char* key = "Jefe";
  const char* data = "what do ya want for nothing?";
  nla::Part part{data, std::strlen(data)};
  uint8_t mac[32];
  nla::Hmac(key, 4, &part, 1, mac);
  const uint8_t want[32] = {0x5b, 0xdc, 0xc1, 0x46, 0xbf, 0x60, 0x75, 0x4e, 0x6a, 0x04, 0x24, 0x26, 0x08, 0x95, 0x75, 0xc7,
                            0x5a, 0x00, 0x3f, 0x08, 0x9d, 0x27, 0x39, 0x83, 0x9d, 0xec, 0x58, 0xb9, 0x64, 0xec, 0x38, 0x43};
  bool ok = nla::Equal(mac, want, 32);
  std::printf("rfc4231 case 2: %s\n", ok ? "ok" : "FAILED");
  // A key longer than the block (RFC 4231, test case 6).
  uint8_t long_key[131];
  std::memset(long_key, 0xaa, sizeof long_key);
  const char* d6 = "Test Using Larger Than Block-Size Key - Hash Key First";
  nla::Part p6{d6, std::strlen(d6)};
  nla::Hmac(long_key, sizeof long_key, &p6, 1, mac);
  const uint8_t want6[32] = {0x60, 0xe4, 0x31, 0x59, 0x1e, 0xe0, 0xb6, 0x7f, 0x0d, 0x8a, 0x26, 0xaa, 0xcb, 0xf5, 0xb7, 0x7f,
                             0x8e, 0x0b, 0xc6, 0x21, 0x37, 0x28, 0xc5, 0x14, 0x05, 0x46, 0x04, 0x0f, 0x0e, 0xe3, 0x7f, 0x54};
  bool ok6 = nla::Equal(mac, want6, 32);
  std::printf("rfc4231 case 6: %s\n", ok6 ? "ok" : "FAILED");
  // Proof with ids and nonces 1, 2, 3, 4 repeated, key 0x11 x 32 and the code "123456".
  uint8_t pc[16], hs[16], np[16], nh[16], k[32];
  std::memset(pc, 1, 16); std::memset(hs, 2, 16); std::memset(np, 3, 16); std::memset(nh, 4, 16); std::memset(k, 0x11, 32);
  nla::Proof(k, 32, "nlp-hs", pc, hs, np, nh, mac);
  std::printf("nlp-hs ");
  Hex(mac, 32);
  nla::Proof(reinterpret_cast<const uint8_t*>("123456"), 6, "pair-mask", pc, hs, np, nh, mac);
  std::printf("pair-mask ");
  Hex(mac, 32);
  return ok && ok6 ? 0 : 1;
}
