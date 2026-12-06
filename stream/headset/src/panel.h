// The headset's 2D panel: PC list, home screen (what to start) and the menu shown over a game. Drawn with Android's
// Canvas through JNI (system fonts, any language) into a texture, shown by main.cpp as an OpenXR quad layer and
// pointed at with a controller ray.
#pragma once
#include <GLES3/gl3.h>
#include <jni.h>

#include <string>
#include <vector>

#include "control.h"

struct PanelModel {
  Control::Snapshot ctl;
  bool streaming = false;     // the PC's picture is shown
  bool menu_open = false;     // menu over the game
  bool window = false;        // drawn in the floating window (home screen and, in desktop mode, its top bar)
  bool vr_activity = false;   // drawn in the immersive SteamVR activity (waiting screen and menu over the game)
  bool stream_on = false;     // the stream connection is open (SteamVR or the desktop was picked)
  bool desktop = false;       // desktop mode: the PC's screen is shown (menu: screen, recentre, quit)
  int desktop_screen = 0, desktop_screens = 0;
  int eye_width = 0;
  float fps = 0, mbps = 0, decode_ms = 0;
  // The SteamVR menu's settings, kept on the headset (main.cpp, MenuSettings). -1: what the PC asks for.
  int sharpen = -1;              // percent
  int pc_sharpen = 100;          // the PC's choice, shown next to "Auto"
  bool sharpen_by_runtime = false;   // PICO's super resolution sharpens instead (ours stays off)
  int color = -1;                // nl_protocol.h ColorMode: 0 natural, 1 vivid, 2 saturated
  int pc_color = 0;
  int volume = 100;              // the PC's sound on the headset, percent
  bool mic = true;               // the microphone goes to the PC
  bool mic_used = false;         // the PC asked for the microphone
  bool dimming_available = false;   // the runtime offers local dimming (Quest Pro)
  bool dimming = true;
};

struct PanelAction {
  enum Kind { kNone, kChoose, kShowList, kLaunchSteamVr, kResume, kLaunchDesktop, kNextScreen, kRecenter,
              kQuitDesktop, kBackHome, kSelectScreen, kSharpen, kColor, kVolume, kMic,
              kDimming } kind = kNone;
  Control::Id pc{};
  int screen = 0;             // kSelectScreen: 0-based PC screen
  int value = 0;              // kSharpen, kColor: the choice (-1: the PC's); kVolume: percent; kMic, kDimming: 1 on, 0 off
};

class Panel {
 public:
  static constexpr int kWidth = 1280, kHeight = 800;   // pixels of the panel texture
  static constexpr float kMetersWide = 1.6f, kMetersHigh = 1.0f;
  static constexpr int kDesktopBar = 72;               // the window's bottom bar in desktop mode, panel pixels

  // activity: for the app's resources (the logo); the panel works without it.
  bool Init(JNIEnv* env, jobject activity);
  void Shutdown();
  // Lays out the panel for this model, redraws it when something changed and handles a click at (u, v) (0..1 from the
  // top-left; negative when the ray misses). Returns what the user asked for.
  PanelAction Update(const PanelModel& m, float u, float v, bool click);
  // Draws the panel and the cursor into the bound framebuffer (the quad layer's swapchain image).
  // blend: over what is already drawn (the window's desktop bar, at the bottom; the rest of the panel transparent).
  void Draw(bool blend = false);
  void set_cursor(bool shown) { cursor_shown_ = shown; }
  bool Hit(float u, float v) const;   // over a part of the panel that reacts

 private:
  struct Button {
    int x, y, w, h;
    PanelAction action;
    bool enabled;
  };
  void Paint();
  // Screens
  void PaintGameMenu();
  void PaintDesktopMenu();
  void PaintHome();
  void PaintPcList();
  // Painting (JNI)
  void Clear();
  void Rect(float x, float y, float w, float h, float r, uint32_t argb, float stroke = 0);
  // Rounded rectangle filled with a gradient from c0 to c1 (top to bottom, or left to right).
  void Gradient(float x, float y, float w, float h, float r, uint32_t c0, uint32_t c1, bool horizontal = false);
  void Circle(float cx, float cy, float r, uint32_t argb);
  float Text(const std::string& s, float x, float y, float size, uint32_t argb, bool bold = false, int align = 0,
             float max_w = 0);
  int Wrap(const std::string& s, float x, float y, float size, float line_h, float max_w, uint32_t argb);
  float Measure(const std::string& s, float size, bool bold);
  // Building blocks shared by the screens.
  void Background();
  void Header(const std::string& title);                    // logo and title, top left
  void ConnectionChip(const std::string& pc, float right);  // green dot and the PC's name, ending at `right`
  void Footer();
  void ButtonAt(int x, int y, int w, int h, const std::string& label, PanelAction a, bool primary, bool enabled = true);
  // A row of choices side by side; the selected one is highlighted.
  void Choices(int x, int y, int w, int h, const std::vector<std::string>& labels, int selected,
               const std::vector<PanelAction>& actions, bool enabled = true);
  void Upload();

  JNIEnv* env_ = nullptr;
  jobject bitmap_ = nullptr, canvas_ = nullptr, paint_ = nullptr, normal_ = nullptr, bold_ = nullptr, fill_ = nullptr,
          stroke_ = nullptr, clamp_ = nullptr, logo_ = nullptr;
  jclass gradient_class_ = nullptr;
  jmethodID erase_ = nullptr, draw_round_rect_ = nullptr, draw_text_ = nullptr, set_color_ = nullptr,
            set_text_size_ = nullptr, set_typeface_ = nullptr, set_style_ = nullptr, set_stroke_width_ = nullptr,
            measure_ = nullptr, gradient_ctor_ = nullptr, set_shader_ = nullptr, draw_circle_ = nullptr,
            draw_bitmap_ = nullptr;
  bool french_ = false;
  GLuint tex_ = 0, program_ = 0, vao_ = 0;
  // Layout of the current screen, and what was last painted (to repaint only on change).
  std::vector<Button> buttons_;
  std::string signature_, painted_;
  int hover_ = -1, painted_hover_ = -2;
  float cursor_u_ = -1, cursor_v_ = -1;
  bool cursor_shown_ = true;
  PanelModel model_;
};
