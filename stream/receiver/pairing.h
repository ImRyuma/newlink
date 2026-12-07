// The PCs this receiver is paired with (nl_auth.h) and the receiver's own id: the Windows counterpart of the headset
// app's stream/headset/src/pairing.h, same records, kept in %LOCALAPPDATA%\NewLink\Receiver. Shared by the control
// channel (control.cpp: pairing with a code, then checking the key) and the stream (net.cpp).
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace nlr {

class Pairing {
 public:
  using Id = std::array<uint8_t, 16>;
  using Key = std::array<uint8_t, 32>;

  // Loads the receiver id (created once) and the paired PCs from dir (created if missing).
  void Init(const std::string& dir);
  const std::string& dir() const { return dir_; }
  Id id();
  bool Find(const Id& pc, Key* key);
  void Store(const Id& pc, const Key& key, const std::string& name);   // replaces an older key for that PC
  void Remove(const Id& pc);
  // Counts the keys removed, so the stream checks its PC only when one went.
  uint32_t removals() const { return removals_; }

  static void Random(uint8_t* p, size_t n);   // BCryptGenRandom
  // Opens a file of the receiver's directory (UTF-8 path, _wfopen mode).
  FILE* OpenFile(const std::string& name, const wchar_t* mode) const;

 private:
  struct Pc {
    Id id;
    Key key;
    std::string name;
  };
  void Save();   // under mu_

  std::mutex mu_;
  std::string dir_;
  Id id_{};
  std::vector<Pc> pcs_;
  std::atomic<uint32_t> removals_{0};
};

}  // namespace nlr
