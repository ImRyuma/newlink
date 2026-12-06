// Settings chosen in the menu over a SteamVR game (panel.cpp, PaintGameMenu), kept on the headset in the app's own
// files (menu-settings.txt, key=value lines). They change the picture and the sound on the headset only; -1 means
// "what NewLink on the PC asks for" (StreamConfig).
#pragma once
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

struct MenuSettings {
  int sharpen = -1;   // our sharpening, percent
  int color = -1;     // nl_protocol.h ColorMode: 0 natural, 1 vivid, 2 saturated
  int volume = 100;   // the PC's sound on the headset, percent
  bool mic = true;    // the microphone goes to the PC (muted: silence is sent instead)
  bool dimming = true;   // local dimming, on headsets whose runtime offers it (XR_META_local_dimming)

  void Load(const std::string& path) {
    FILE* f = std::fopen(path.c_str(), "r");
    if (!f) return;
    char line[128];
    while (std::fgets(line, sizeof line, f)) {
      char* eq = std::strchr(line, '=');
      if (!eq) continue;
      *eq = 0;
      const int v = std::atoi(eq + 1);
      if (!std::strcmp(line, "sharpen")) sharpen = v < 0 ? -1 : std::min(100, v);
      else if (!std::strcmp(line, "color")) color = v < 0 || v > 2 ? -1 : v;
      else if (!std::strcmp(line, "volume")) volume = std::max(0, std::min(100, v));
      else if (!std::strcmp(line, "mic")) mic = v != 0;
      else if (!std::strcmp(line, "dimming")) dimming = v != 0;
    }
    std::fclose(f);
  }

  // Written to a temporary file, then renamed: a crash never leaves half a file.
  bool Save(const std::string& path) const {
    const std::string tmp = path + ".tmp";
    FILE* f = std::fopen(tmp.c_str(), "w");
    if (!f) return false;
    std::fprintf(f, "sharpen=%d\ncolor=%d\nvolume=%d\nmic=%d\ndimming=%d\n", sharpen, color, volume, mic ? 1 : 0,
                 dimming ? 1 : 0);
    const bool ok = std::fclose(f) == 0;
    return ok && std::rename(tmp.c_str(), path.c_str()) == 0;
  }
};
