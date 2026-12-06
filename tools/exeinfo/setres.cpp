// setres: writes every resource of a compiled .res file into an .exe (replacing same type/name/language).
// Usage: setres.exe <target.exe> <resources.res>
// Used by tools/exe-info.ps1 to give NewLink's executables their own name, version and icon.
// SPDX-License-Identifier: GPL-3.0-or-later
#include <windows.h>

#include <cstdio>
#include <vector>

namespace {
// A .res name or type field: 0xFFFF followed by an ordinal, or a NUL-terminated UTF-16 string.
const BYTE* ReadId(const BYTE* p, LPCWSTR* out, WORD* ordinal) {
  const WORD* w = reinterpret_cast<const WORD*>(p);
  if (w[0] == 0xFFFF) {
    *ordinal = w[1];
    *out = MAKEINTRESOURCEW(w[1]);
    return p + 4;
  }
  *out = reinterpret_cast<LPCWSTR>(p);
  while (*w) w++;
  return reinterpret_cast<const BYTE*>(w + 1);
}
const BYTE* Align4(const BYTE* p, const BYTE* base) { return base + ((p - base + 3) & ~3); }
}  // namespace

int wmain(int argc, wchar_t** argv) {
  if (argc != 3) { fwprintf(stderr, L"usage: setres <target.exe> <resources.res>\n"); return 2; }
  FILE* f = nullptr;
  if (_wfopen_s(&f, argv[2], L"rb") != 0 || !f) { fwprintf(stderr, L"cannot read %s\n", argv[2]); return 1; }
  std::vector<BYTE> res;
  BYTE chunk[65536];
  size_t n;
  while ((n = fread(chunk, 1, sizeof chunk, f)) > 0) res.insert(res.end(), chunk, chunk + n);
  fclose(f);

  HANDLE h = BeginUpdateResourceW(argv[1], FALSE);
  if (!h) { fwprintf(stderr, L"cannot open %s (%lu)\n", argv[1], GetLastError()); return 1; }
  const BYTE* base = res.data();
  const BYTE* p = base;
  const BYTE* end = base + res.size();
  int written = 0;
  while (p + 8 <= end) {
    const DWORD dataSize = *reinterpret_cast<const DWORD*>(p);
    const DWORD headerSize = *reinterpret_cast<const DWORD*>(p + 4);
    LPCWSTR type, name;
    WORD typeOrd = 0, nameOrd = 0;
    ReadId(ReadId(p + 8, &type, &typeOrd), &name, &nameOrd);
    // The header ends with DataVersion (4), MemoryFlags (2), LanguageId (2), Version (4), Characteristics (4).
    const WORD lang = *reinterpret_cast<const WORD*>(p + headerSize - 10);
    const BYTE* data = p + headerSize;
    if (data + dataSize > end) break;
    if (!(typeOrd == 0 && IS_INTRESOURCE(type) && dataSize == 0)) {  // skip the empty entry that starts every .res
      if (!UpdateResourceW(h, type, name, lang, const_cast<BYTE*>(data), dataSize)) {
        fwprintf(stderr, L"UpdateResource failed (%lu)\n", GetLastError());
        EndUpdateResourceW(h, TRUE);
        return 1;
      }
      written++;
    }
    p = Align4(data + dataSize, base);
  }
  if (!EndUpdateResourceW(h, FALSE)) { fwprintf(stderr, L"EndUpdateResource failed (%lu)\n", GetLastError()); return 1; }
  wprintf(L"%d resources written to %s\n", written, argv[1]);
  return 0;
}
