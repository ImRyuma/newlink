// SPDX-License-Identifier: GPL-3.0-or-later
#include "pairing.h"

#include <windows.h>
#include <bcrypt.h>

#include <cstdio>
#include <cstring>

namespace nlr {
namespace {
constexpr size_t kNameSize = 48;
constexpr size_t kRecord = 16 + 32 + kNameSize;   // paired_pcs: one record per PC (id, key, name zero-padded)

std::wstring Wide(const std::string& s) {
  int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
  std::wstring w(n > 0 ? size_t(n) : 1, L'\0');
  if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
  w.resize(wcslen(w.c_str()));
  return w;
}
FILE* Open(const std::string& path, const wchar_t* mode) { return _wfopen(Wide(path).c_str(), mode); }
}  // namespace

void Pairing::Random(uint8_t* p, size_t n) {
  if (BCryptGenRandom(nullptr, p, ULONG(n), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) std::abort();   // no weak keys
}

FILE* Pairing::OpenFile(const std::string& name, const wchar_t* mode) const { return Open(dir_ + "\\" + name, mode); }

void Pairing::Init(const std::string& dir) {
  std::lock_guard<std::mutex> g(mu_);
  dir_ = dir;
  // Create every level of the directory.
  std::wstring w = Wide(dir_);
  for (size_t i = 3; i <= w.size(); i++)
    if (i == w.size() || w[i] == L'\\' || w[i] == L'/') CreateDirectoryW(w.substr(0, i).c_str(), nullptr);
  const std::string idf = dir_ + "\\receiver_id";
  FILE* f = Open(idf, L"rb");
  const bool have_id = f && std::fread(id_.data(), 1, 16, f) == 16;
  if (f) std::fclose(f);
  if (!have_id) {
    Random(id_.data(), 16);
    if ((f = Open(idf, L"wb"))) { std::fwrite(id_.data(), 1, 16, f); std::fclose(f); }
  }
  pcs_.clear();
  if ((f = Open(dir_ + "\\paired_pcs", L"rb"))) {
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
}

Pairing::Id Pairing::id() {
  std::lock_guard<std::mutex> g(mu_);
  return id_;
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
  const std::string tmp = dir_ + "\\paired_pcs.tmp", path = dir_ + "\\paired_pcs";
  FILE* f = Open(tmp, L"wb");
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
  if (ok) MoveFileExW(Wide(tmp).c_str(), Wide(path).c_str(), MOVEFILE_REPLACE_EXISTING);
}

}  // namespace nlr
