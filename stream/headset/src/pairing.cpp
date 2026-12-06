#include "pairing.h"

#include <android/log.h>
#include <fcntl.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "NewLink", __VA_ARGS__)

namespace {
constexpr size_t kNameSize = 48;
constexpr size_t kRecord = 16 + 32 + kNameSize;   // paired_pcs: one record per PC (id, key, name zero-padded)
}  // namespace

Pairing& SharedPairing() {
  static Pairing p;
  return p;
}

void Pairing::Random(uint8_t* p, size_t n) {
  int r = open("/dev/urandom", O_RDONLY);
  size_t done = 0;
  if (r >= 0) {
    while (done < n) {
      ssize_t k = read(r, p + done, n - done);
      if (k <= 0) break;
      done += size_t(k);
    }
    close(r);
  }
  if (done < n) LOGI("pairing: /dev/urandom failed");
}

void Pairing::Init(const std::string& files_dir) {
  std::lock_guard<std::mutex> g(mu_);
  if (loaded_) return;
  loaded_ = true;
  dir_ = files_dir;
  std::string idf = dir_ + "/headset_id";
  FILE* f = std::fopen(idf.c_str(), "rb");
  bool have_id = f && std::fread(headset_id_.data(), 1, 16, f) == 16;
  if (f) std::fclose(f);
  if (!have_id) {
    Random(headset_id_.data(), 16);
    if ((f = std::fopen(idf.c_str(), "wb"))) { std::fwrite(headset_id_.data(), 1, 16, f); std::fclose(f); }
  }
  if ((f = std::fopen((dir_ + "/paired_pcs").c_str(), "rb"))) {
    uint8_t rec[kRecord];
    while (std::fread(rec, 1, kRecord, f) == kRecord) {
      Pc pc;
      std::memcpy(pc.id.data(), rec, 16);
      std::memcpy(pc.key.data(), rec + 16, 32);
      pc.name.assign(reinterpret_cast<const char*>(rec + 48), strnlen(reinterpret_cast<const char*>(rec + 48), kNameSize));
      pcs_.push_back(pc);
    }
    std::fclose(f);
  }
  LOGI("pairing: %zu paired PC(s)", pcs_.size());
}

Pairing::Id Pairing::headset_id() {
  std::lock_guard<std::mutex> g(mu_);
  return headset_id_;
}

bool Pairing::Find(const Id& pc, Key* key) {
  std::lock_guard<std::mutex> g(mu_);
  for (auto& p : pcs_)
    if (p.id == pc) {
      if (key) *key = p.key;
      return true;
    }
  return false;
}

void Pairing::Store(const Id& pc, const Key& key, const std::string& name) {
  std::lock_guard<std::mutex> g(mu_);
  bool found = false;
  for (auto& p : pcs_)
    if (p.id == pc) { p.key = key; p.name = name; found = true; }
  if (!found) pcs_.push_back({pc, key, name});
  Save();
}

void Pairing::Remove(const Id& pc) {
  std::lock_guard<std::mutex> g(mu_);
  for (size_t i = 0; i < pcs_.size(); i++)
    if (pcs_[i].id == pc) { pcs_.erase(pcs_.begin() + long(i)); Save(); removals_++; return; }
}

void Pairing::Save() {
  std::string tmp = dir_ + "/paired_pcs.tmp";
  FILE* f = std::fopen(tmp.c_str(), "wb");
  if (!f) return;
  bool ok = true;
  for (auto& p : pcs_) {
    uint8_t rec[kRecord] = {};
    std::memcpy(rec, p.id.data(), 16);
    std::memcpy(rec + 16, p.key.data(), 32);
    std::memcpy(rec + 48, p.name.data(), p.name.size() < kNameSize - 1 ? p.name.size() : kNameSize - 1);
    ok &= std::fwrite(rec, 1, kRecord, f) == kRecord;
  }
  ok &= std::fclose(f) == 0;
  if (ok) std::rename(tmp.c_str(), (dir_ + "/paired_pcs").c_str());
}
