// The PCs this headset is paired with (nl_auth.h) and the headset's own id, kept in the app's private files. Shared
// by the control channel (control.cpp: pairing with a code, then checking the key) and the stream (net.cpp: only a
// paired PC gets the tracking and the microphone).
#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

class Pairing {
 public:
  using Id = std::array<uint8_t, 16>;
  using Key = std::array<uint8_t, 32>;

  // Loads the headset id (created once) and the paired PCs from files_dir. Only the first call does anything.
  void Init(const std::string& files_dir);
  Id headset_id();
  bool Find(const Id& pc, Key* key);
  void Store(const Id& pc, const Key& key, const std::string& name);   // replaces an older key for that PC
  void Remove(const Id& pc);
  // Counts the keys removed, so the stream (net.cpp) checks its PC only when one went.
  uint32_t removals() const { return removals_; }

  static void Random(uint8_t* p, size_t n);   // /dev/urandom

 private:
  struct Pc {
    Id id;
    Key key;
    std::string name;
  };
  void Save();   // under mu_

  std::mutex mu_;
  bool loaded_ = false;
  std::string dir_;
  Id headset_id_{};
  std::vector<Pc> pcs_;
  std::atomic<uint32_t> removals_{0};
};

Pairing& SharedPairing();
