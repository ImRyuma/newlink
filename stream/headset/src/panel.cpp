#include "panel.h"

#include "shared.h"

#include <android/bitmap.h>
#include <android/log.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>

#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "NewLink", __VA_ARGS__)

namespace {

int64_t NowNs() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return int64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

// Texts shown by the panel, English and French (picked from the headset's language).
struct Strings {
  const char *choose_pc, *list_hint, *searching, *searching_hint, *last_used, *available, *steamvr_open, *connect,
      *connecting_to, *waiting_for, *waiting_hint, *other_pc, *connected_to, *change_pc, *home_title, *steamvr,
      *steamvr_desc, *start_steamvr, *starting, *steamvr_waiting, *steamvr_failed, *desktop, *desktop_desc, *soon,
      *menu_hint_home, *picture, *per_eye, *bitrate, *decoding, *per_frame, *resume, *menu_hint, *footer /* "NewLink <version>" */,
      *show_desktop, *opening_desktop, *desktop_failed, *desktop_steamvr, *desktop_update, *screen_of, *next_screen,
      *recenter, *quit_desktop, *desktop_controls, *join_steamvr, *back_home, *steamvr_connecting, *screen_n,
      *pair_title, *pair_hint, *pair_wrong,
      // SteamVR menu settings
      *picture_sound, *sharpness, *colors, *pc_sound, *microphone, *auto_, *off, *low, *medium, *high, *max,
      *natural, *vivid, *saturated, *on, *muted, *sharpness_runtime, *mic_unused, *saved_hint, *dimming, *dimming_note;
};
const Strings kEn = {
    "Choose your PC",
    "PCs on this network with NewLink open. If yours is missing, open NewLink on it.",
    "Looking for PCs…",
    "Open NewLink on your PC, on the same network as the headset.",
    "Last used", "Available", "SteamVR open", "Connect",
    "Connecting to %s…", "Waiting for %s",
    "Open NewLink on this PC: the headset connects as soon as it hears it.",
    "Choose another PC", "Connected to %s", "Change PC",
    "What do you want to start?", "SteamVR",
    "Your VR games and apps. NewLink starts SteamVR on the PC if it is not open yet.",
    "Start SteamVR", "Starting SteamVR…", "SteamVR is open, waiting for its picture…",
    "The PC could not start SteamVR.",
    "Windows desktop", "Your PC screen on a big virtual screen, used with the controller.", "Coming soon",
    "During a game, hold the menu button of the left controller to open the NewLink menu.",
    "Picture", "%d px per eye", "Bitrate", "Decoding", "per picture", "Resume",
    "Hold the menu button of the left controller to open this menu. A short press closes it.",
    "NewLink %s",
    "Show the desktop", "Opening the desktop…", "The PC could not open the desktop.",
    "Close SteamVR on the PC to use the desktop.", "Update NewLink on the PC to use the desktop.",
    "Screen %d of %d", "Next screen", "Recentre", "Leave the desktop",
    "Trigger: click · Grip: right click · Stick: scroll · Stick click: middle click. Hold the menu button of the "
    "left controller to open this menu.",
    "Join SteamVR", "Back to home", "Waiting for SteamVR's picture from %s…", "Screen %d",
    "Pair with %s",
    "Type this code in NewLink on %s. It is asked only once: the headset then connects to this PC by itself.",
    "Wrong code. Type the code shown above.",
    "Picture and sound", "Post-Sharpening", "Colours", "PC sound", "Microphone", "Auto", "Off", "Low", "Medium", "High",
    "Max", "Natural", "Vivid", "Saturated", "On", "Muted",
    "The headset's super resolution sharpens the picture.", "The PC does not use it.",
    "Kept on this headset. Auto follows the settings of NewLink on the PC.",
    "Local dimming", "Deeper blacks; may glow around bright objects.",
};
const Strings kFr = {
    "Choisis ton PC",
    "Les PC de ce réseau où NewLink est ouvert. Si le tien n'apparaît pas, ouvre NewLink dessus.",
    "Recherche des PC…",
    "Ouvre NewLink sur ton PC, sur le même réseau que le casque.",
    "Dernier utilisé", "Disponible", "SteamVR ouvert", "Se connecter",
    "Connexion à %s…", "En attente de %s",
    "Ouvre NewLink sur ce PC : le casque se connecte dès qu'il l'entend.",
    "Choisir un autre PC", "Connecté à %s", "Changer de PC",
    "Que veux-tu lancer ?", "SteamVR",
    "Tes jeux et applis VR. NewLink démarre SteamVR sur le PC s'il n'est pas déjà ouvert.",
    "Lancer SteamVR", "Démarrage de SteamVR…", "SteamVR est ouvert, en attente de l'image…",
    "Le PC n'a pas pu lancer SteamVR.",
    "Bureau Windows", "Ton écran de PC sur un grand écran virtuel, piloté avec la manette.",
    "Bientôt disponible",
    "Pendant un jeu, maintiens le bouton menu de la manette gauche pour ouvrir le menu NewLink.",
    "Image", "%d px par œil", "Débit", "Décodage", "par image", "Reprendre",
    "Maintiens le bouton menu de la manette gauche pour ouvrir ce menu. Un appui court le ferme.",
    "NewLink %s",
    "Afficher le bureau", "Ouverture du bureau…", "Le PC n'a pas pu ouvrir le bureau.",
    "Ferme SteamVR sur le PC pour utiliser le bureau.", "Mets à jour NewLink sur le PC pour utiliser le bureau.",
    "Écran %d sur %d", "Écran suivant", "Recentrer", "Quitter le bureau",
    "Gâchette : clic · Grip : clic droit · Joystick : défilement · Clic du joystick : clic du milieu. Maintiens le "
    "bouton menu de la manette gauche pour ouvrir ce menu.",
    "Rejoindre SteamVR", "Retour à l'accueil", "En attente de l'image de SteamVR depuis %s…", "Écran %d",
    "Appairer avec %s",
    "Tape ce code dans NewLink sur %s. Il n'est demandé qu'une fois : le casque se connecte ensuite tout seul à ce PC.",
    "Code incorrect. Tape le code affiché ci-dessus.",
    "Image et son", "Post-Sharpening", "Couleurs", "Son du PC", "Micro", "Auto", "Aucune", "Faible", "Moyenne", "Forte",
    "Max", "Naturelles", "Vives", "Saturées", "Activé", "Coupé",
    "La super résolution du casque rend déjà l'image nette.", "Le PC ne l'utilise pas.",
    "Gardé sur ce casque. Auto suit les réglages de NewLink sur le PC.",
    "Local dimming", "Noirs plus profonds ; léger halo autour des objets clairs.",
};

std::string Format(const char* f, const std::string& a) {
  char b[256];
  std::snprintf(b, sizeof b, f, a.c_str());
  return b;
}

// Colours (ARGB, sRGB). Night blue background, indigo to violet accent.
constexpr uint32_t kText = 0xFFF4F5FF, kDim = 0xB3F4F5FF, kFaint = 0x80F4F5FF, kInk = 0xFF0B0D1D,
                   kAccent = 0xFF7C95FF, kAccent2 = 0xFFA78BFA, kGreen = 0xFF5FD3A0, kWarn = 0xFFFFB38A,
                   kBgTop = 0xFF181B3D, kBgBottom = 0xFF0C0E22, kSurface = 0x14FFFFFF, kSurfaceHover = 0x24FFFFFF,
                   kBorder = 0x24FFFFFF, kBgWindow = 0xFF12152F;
// Layout: margins and type scale.
constexpr float L = 56, R = Panel::kWidth - 56.0f, W = R - L;
constexpr float kTitle = 34, kBody = 21, kSmall = 18;
constexpr int kLogo = 84;   // header logo, panel pixels (the image has a margin around the links)

const char* kVs = R"(#version 300 es
out vec2 uv;
void main() {
  vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
  uv = vec2(p.x, 1.0 - p.y);
  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
})";
// The texture is sRGB (decoded when sampled) and premultiplied, like the swapchain the quad layer reads.
const char* kFs = R"(#version 300 es
precision mediump float;
uniform sampler2D tex;
uniform vec2 cursor;   // texture pixels, negative: no cursor
in vec2 uv;
out vec4 color;
void main() {
  vec4 c = texture(tex, uv);
  if (cursor.x >= 0.0) {
    float d = length(uv * vec2(1280.0, 800.0) - cursor);
    float dot_a = 1.0 - smoothstep(7.0, 9.0, d);
    float ring_a = (1.0 - smoothstep(9.0, 12.0, d)) * 0.55;
    c = vec4(0.0, 0.0, 0.0, ring_a) + c * (1.0 - ring_a);
    c = vec4(vec3(dot_a), dot_a) + c * (1.0 - dot_a);
  }
  color = c;
})";

GLuint Compile(GLenum type, const char* src) {
  GLuint s = glCreateShader(type);
  glShaderSource(s, 1, &src, nullptr);
  glCompileShader(s);
  GLint ok = 0;
  glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[1024];
    glGetShaderInfoLog(s, sizeof log, nullptr, log);
    LOGE("panel shader: %s", log);
  }
  return s;
}

}  // namespace

bool Panel::Init(JNIEnv* env, jobject activity) {
  env_ = env;
  auto global = [&](jobject o) {
    jobject g = o ? env->NewGlobalRef(o) : nullptr;
    if (o) env->DeleteLocalRef(o);
    return g;
  };
  jclass bmp = env->FindClass("android/graphics/Bitmap");
  jclass cfg = env->FindClass("android/graphics/Bitmap$Config");
  jclass canvas = env->FindClass("android/graphics/Canvas");
  jclass paint = env->FindClass("android/graphics/Paint");
  jclass style = env->FindClass("android/graphics/Paint$Style");
  jclass face = env->FindClass("android/graphics/Typeface");
  jclass gradient = env->FindClass("android/graphics/LinearGradient");
  jclass tile = env->FindClass("android/graphics/Shader$TileMode");
  if (!bmp || !cfg || !canvas || !paint || !style || !face || !gradient || !tile) {
    if (env->ExceptionCheck()) env->ExceptionClear();
    LOGE("panel: android.graphics classes not found");
    return false;
  }
  jobject argb = env->GetStaticObjectField(cfg, env->GetStaticFieldID(cfg, "ARGB_8888", "Landroid/graphics/Bitmap$Config;"));
  bitmap_ = global(env->CallStaticObjectMethod(
      bmp, env->GetStaticMethodID(bmp, "createBitmap", "(IILandroid/graphics/Bitmap$Config;)Landroid/graphics/Bitmap;"),
      kWidth, kHeight, argb));
  env->DeleteLocalRef(argb);
  canvas_ = global(env->NewObject(canvas, env->GetMethodID(canvas, "<init>", "(Landroid/graphics/Bitmap;)V"), bitmap_));
  paint_ = global(env->NewObject(paint, env->GetMethodID(paint, "<init>", "(I)V"), 1 /* ANTI_ALIAS_FLAG */));
  jmethodID create = env->GetStaticMethodID(face, "create", "(Ljava/lang/String;I)Landroid/graphics/Typeface;");
  jstring fam = env->NewStringUTF("sans-serif");
  normal_ = global(env->CallStaticObjectMethod(face, create, fam, 0));
  env->DeleteLocalRef(fam);
  fam = env->NewStringUTF("sans-serif-medium");
  bold_ = global(env->CallStaticObjectMethod(face, create, fam, 0));
  env->DeleteLocalRef(fam);
  fill_ = global(env->GetStaticObjectField(style, env->GetStaticFieldID(style, "FILL", "Landroid/graphics/Paint$Style;")));
  stroke_ = global(env->GetStaticObjectField(style, env->GetStaticFieldID(style, "STROKE", "Landroid/graphics/Paint$Style;")));
  clamp_ = global(env->GetStaticObjectField(tile, env->GetStaticFieldID(tile, "CLAMP", "Landroid/graphics/Shader$TileMode;")));
  gradient_class_ = static_cast<jclass>(env->NewGlobalRef(gradient));
  gradient_ctor_ = env->GetMethodID(gradient, "<init>", "(FFFFIILandroid/graphics/Shader$TileMode;)V");
  erase_ = env->GetMethodID(bmp, "eraseColor", "(I)V");
  draw_round_rect_ = env->GetMethodID(canvas, "drawRoundRect", "(FFFFFFLandroid/graphics/Paint;)V");
  draw_circle_ = env->GetMethodID(canvas, "drawCircle", "(FFFLandroid/graphics/Paint;)V");
  draw_text_ = env->GetMethodID(canvas, "drawText", "(Ljava/lang/String;FFLandroid/graphics/Paint;)V");
  set_color_ = env->GetMethodID(paint, "setColor", "(I)V");
  set_text_size_ = env->GetMethodID(paint, "setTextSize", "(F)V");
  set_typeface_ = env->GetMethodID(paint, "setTypeface", "(Landroid/graphics/Typeface;)Landroid/graphics/Typeface;");
  set_style_ = env->GetMethodID(paint, "setStyle", "(Landroid/graphics/Paint$Style;)V");
  set_stroke_width_ = env->GetMethodID(paint, "setStrokeWidth", "(F)V");
  set_shader_ = env->GetMethodID(paint, "setShader", "(Landroid/graphics/Shader;)Landroid/graphics/Shader;");
  measure_ = env->GetMethodID(paint, "measureText", "(Ljava/lang/String;)F");
  draw_bitmap_ = env->GetMethodID(canvas, "drawBitmap", "(Landroid/graphics/Bitmap;FFLandroid/graphics/Paint;)V");
  // The logo (@drawable/logo, assets/icon-256.png), scaled once to the header's size. Without it the header shows
  // the name alone.
  if (activity) {
    jclass act = env->GetObjectClass(activity);
    jobject res = env->CallObjectMethod(activity, env->GetMethodID(act, "getResources", "()Landroid/content/res/Resources;"));
    jobject pkg = env->CallObjectMethod(activity, env->GetMethodID(act, "getPackageName", "()Ljava/lang/String;"));
    jclass resc = env->FindClass("android/content/res/Resources");
    jclass factory = env->FindClass("android/graphics/BitmapFactory");
    if (res && pkg && resc && factory && !env->ExceptionCheck()) {
      jstring name = env->NewStringUTF("logo"), type = env->NewStringUTF("drawable");
      jint id = env->CallIntMethod(res, env->GetMethodID(resc, "getIdentifier",
                                   "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)I"), name, type, pkg);
      if (id && !env->ExceptionCheck()) {
        jobject full = env->CallStaticObjectMethod(factory, env->GetStaticMethodID(factory, "decodeResource",
                           "(Landroid/content/res/Resources;I)Landroid/graphics/Bitmap;"), res, id);
        if (full && !env->ExceptionCheck()) {
          logo_ = global(env->CallStaticObjectMethod(bmp, env->GetStaticMethodID(bmp, "createScaledBitmap",
                             "(Landroid/graphics/Bitmap;IIZ)Landroid/graphics/Bitmap;"), full, kLogo, kLogo, JNI_TRUE));
          env->DeleteLocalRef(full);
        }
      }
      env->DeleteLocalRef(name);
      env->DeleteLocalRef(type);
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
    if (!logo_) LOGE("panel: logo not found");
    for (jobject o : {static_cast<jobject>(act), res, pkg, static_cast<jobject>(resc), static_cast<jobject>(factory)})
      if (o) env->DeleteLocalRef(o);
  }
  // Language: java.util.Locale.getDefault().getLanguage()
  jclass loc = env->FindClass("java/util/Locale");
  if (loc) {
    jobject l = env->CallStaticObjectMethod(loc, env->GetStaticMethodID(loc, "getDefault", "()Ljava/util/Locale;"));
    auto lang = static_cast<jstring>(env->CallObjectMethod(l, env->GetMethodID(loc, "getLanguage", "()Ljava/lang/String;")));
    if (lang) {
      const char* c = env->GetStringUTFChars(lang, nullptr);
      french_ = c && std::strcmp(c, "fr") == 0;
      env->ReleaseStringUTFChars(lang, c);
      env->DeleteLocalRef(lang);
    }
    env->DeleteLocalRef(l);
    env->DeleteLocalRef(loc);
  }
  for (jclass c : {bmp, cfg, canvas, paint, style, face, gradient, tile}) env->DeleteLocalRef(c);
  if (env->ExceptionCheck() || !bitmap_ || !canvas_ || !paint_ || !draw_text_ || !measure_ || !gradient_ctor_ ||
      !set_shader_ || !draw_circle_ || !clamp_) {
    env->ExceptionClear();
    LOGE("panel: Canvas setup failed");
    return false;
  }

  glGenTextures(1, &tex_);
  glBindTexture(GL_TEXTURE_2D, tex_);
  glTexStorage2D(GL_TEXTURE_2D, 1, GL_SRGB8_ALPHA8, kWidth, kHeight);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  program_ = glCreateProgram();
  glAttachShader(program_, Compile(GL_VERTEX_SHADER, kVs));
  glAttachShader(program_, Compile(GL_FRAGMENT_SHADER, kFs));
  glLinkProgram(program_);
  GLint ok = 0;
  glGetProgramiv(program_, GL_LINK_STATUS, &ok);
  glGenVertexArrays(1, &vao_);
  return ok != 0;
}

void Panel::Shutdown() {
  if (!env_) return;
  for (jobject* o : {&bitmap_, &canvas_, &paint_, &normal_, &bold_, &fill_, &stroke_, &clamp_, &logo_})
    if (*o) { env_->DeleteGlobalRef(*o); *o = nullptr; }
  if (gradient_class_) { env_->DeleteGlobalRef(gradient_class_); gradient_class_ = nullptr; }
  env_ = nullptr;
}

// ------------------------------------------------------------------ painting

void Panel::Clear() { env_->CallVoidMethod(bitmap_, erase_, 0); }

void Panel::Rect(float x, float y, float w, float h, float r, uint32_t argb, float stroke) {
  env_->CallVoidMethod(paint_, set_color_, jint(argb));
  env_->CallVoidMethod(paint_, set_style_, stroke > 0 ? stroke_ : fill_);
  if (stroke > 0) {
    env_->CallVoidMethod(paint_, set_stroke_width_, stroke);
    x += stroke / 2; y += stroke / 2; w -= stroke; h -= stroke;   // stroke inside the box
  }
  env_->CallVoidMethod(canvas_, draw_round_rect_, x, y, x + w, y + h, r, r, paint_);
  env_->CallVoidMethod(paint_, set_style_, fill_);
}

void Panel::Gradient(float x, float y, float w, float h, float r, uint32_t c0, uint32_t c1, bool horizontal) {
  jobject g = env_->NewObject(gradient_class_, gradient_ctor_, x, y, horizontal ? x + w : x, horizontal ? y : y + h,
                              jint(c0), jint(c1), clamp_);
  env_->CallVoidMethod(paint_, set_color_, jint(0xFFFFFFFF));   // the shader's colours, not tinted
  jobject old = env_->CallObjectMethod(paint_, set_shader_, g);
  if (old) env_->DeleteLocalRef(old);
  env_->CallVoidMethod(paint_, set_style_, fill_);
  env_->CallVoidMethod(canvas_, draw_round_rect_, x, y, x + w, y + h, r, r, paint_);
  old = env_->CallObjectMethod(paint_, set_shader_, nullptr);
  if (old) env_->DeleteLocalRef(old);
  env_->DeleteLocalRef(g);
}

void Panel::Circle(float cx, float cy, float r, uint32_t argb) {
  env_->CallVoidMethod(paint_, set_color_, jint(argb));
  env_->CallVoidMethod(paint_, set_style_, fill_);
  env_->CallVoidMethod(canvas_, draw_circle_, cx, cy, r, paint_);
}

float Panel::Measure(const std::string& s, float size, bool bold) {
  env_->CallVoidMethod(paint_, set_text_size_, size);
  jobject old = env_->CallObjectMethod(paint_, set_typeface_, bold ? bold_ : normal_);
  if (old) env_->DeleteLocalRef(old);
  jstring js = env_->NewStringUTF(s.c_str());
  float w = env_->CallFloatMethod(paint_, measure_, js);
  env_->DeleteLocalRef(js);
  return w;
}

float Panel::Text(const std::string& text, float x, float y, float size, uint32_t argb, bool bold, int align,
                  float max_w) {
  std::string s = text;
  float w = Measure(s, size, bold);
  if (max_w > 0 && w > max_w) {   // cut on a character boundary and add an ellipsis
    while (!s.empty() && (w = Measure(s + "…", size, bold)) > max_w) {
      size_t n = s.size() - 1;
      while (n > 0 && (uint8_t(s[n]) & 0xC0) == 0x80) n--;
      s.resize(n);
    }
    s += "…";
  }
  float left = align == 1 ? x - w / 2 : align == 2 ? x - w : x;
  env_->CallVoidMethod(paint_, set_color_, jint(argb));
  jstring js = env_->NewStringUTF(s.c_str());
  env_->CallVoidMethod(canvas_, draw_text_, js, left, y, paint_);
  env_->DeleteLocalRef(js);
  return w;
}

int Panel::Wrap(const std::string& s, float x, float y, float size, float line_h, float max_w, uint32_t argb) {
  std::string line;
  int lines = 0;
  size_t i = 0;
  while (i <= s.size()) {
    size_t j = s.find(' ', i);
    if (j == std::string::npos) j = s.size();
    std::string word = s.substr(i, j - i);
    std::string next = line.empty() ? word : line + " " + word;
    if (!line.empty() && Measure(next, size, false) > max_w) {
      Text(line, x, y + lines++ * line_h, size, argb);
      line = word;
    } else {
      line = next;
    }
    i = j + 1;
  }
  if (!line.empty()) Text(line, x, y + lines++ * line_h, size, argb);
  return lines;
}

// ------------------------------------------------------------------ building blocks

void Panel::Background() {
  if (model_.window) {   // the floating window: one flat colour, the same as the window's margins (window_app.cpp)
    Rect(0, 0, kWidth, kHeight, 0, kBgWindow);
    return;
  }
  // In the headset's 3D view: a rounded card with a fine border and a light top edge.
  // Opaque: the game or SteamVR's dashboard behind would make the text hard to read.
  Gradient(0, 0, kWidth, kHeight, 36, kBgTop, kBgBottom);
  Gradient(2, 2, kWidth - 4, 140, 34, 0x14A78BFA, 0x00A78BFA);
  Rect(0, 0, kWidth, kHeight, 36, kBorder, 2);
}

void Panel::Header(const std::string& title) {
  // NewLink's logo (two links), then the title.
  float x = L;
  if (logo_) {
    env_->CallVoidMethod(paint_, set_color_, jint(0xFFFFFFFF));
    env_->CallVoidMethod(canvas_, draw_bitmap_, logo_, L - 12, 26.0f, paint_);
    x += kLogo - 6;
  }
  Text(title, x, 80, kTitle, kText, true, 0, W * 0.55f);
}

void Panel::ConnectionChip(const std::string& pc, float right) {
  const float size = kSmall + 1;
  const float tw = std::min(Measure(pc, size, true), 260.0f);
  const float w = tw + 64, h = 44, x = right - w, y = 46;
  Rect(x, y, w, h, h / 2, 0x245FD3A0);
  Circle(x + 24, y + h / 2, 7, kGreen);
  Text(pc, x + 42, y + h / 2 + size * 0.36f, size, kText, true, 0, 260);
}

void Panel::Footer() {
  const Strings& t = french_ ? kFr : kEn;
  Text(Format(t.footer, kAppVersionName), L, kHeight - 26.0f, 16, kFaint);
}

void Panel::ButtonAt(int x, int y, int w, int h, const std::string& label, PanelAction a, bool primary, bool enabled) {
  bool hover = enabled && hover_ == int(buttons_.size());
  const float r = h / 2.0f;
  if (!enabled) {
    Rect(x, y, w, h, r, 0x12FFFFFF);
  } else if (primary) {
    if (hover) Gradient(x, y, w, h, r, 0xFFA3B4FF, 0xFFC4B2FF, true);
    else Gradient(x, y, w, h, r, kAccent, kAccent2, true);
  } else {
    Rect(x, y, w, h, r, hover ? 0x33FFFFFF : 0x1FFFFFFF);
  }
  float size = h >= 60 ? 22 : 20;
  Text(label, x + w / 2.0f, y + h / 2.0f + size * 0.36f, size, !enabled ? kFaint : primary ? kInk : kText, true, 1,
       w - 32);
  buttons_.push_back({x, y, w, h, a, enabled});
}

void Panel::Choices(int x, int y, int w, int h, const std::vector<std::string>& labels, int selected,
                    const std::vector<PanelAction>& actions, bool enabled) {
  // A track holding the choices; the selected one is filled with the accent.
  Rect(x, y, w, h, h / 2.0f, 0x12FFFFFF);
  const int n = int(labels.size());
  const float cw = float(w - 8) / n;
  for (int i = 0; i < n; i++) {
    const float cx = x + 4 + i * cw;
    const bool hover = enabled && hover_ == int(buttons_.size());
    if (i == selected) {
      if (enabled) Gradient(cx, y + 4, cw, h - 8, (h - 8) / 2.0f, kAccent, kAccent2, true);
      else Rect(cx, y + 4, cw, h - 8, (h - 8) / 2.0f, 0x26FFFFFF);
    } else if (hover) {
      Rect(cx, y + 4, cw, h - 8, (h - 8) / 2.0f, kSurfaceHover);
    }
    const uint32_t color = !enabled ? kFaint : i == selected ? kInk : kText;
    Text(labels[size_t(i)], cx + cw / 2, y + h / 2.0f + 19 * 0.36f, 19, color, i == selected, 1, cw - 16);
    buttons_.push_back({int(cx), y, int(cw), h, actions[size_t(i)], enabled && i != selected});
  }
}

void Panel::Upload() {
  void* px = nullptr;
  AndroidBitmapInfo info;
  if (AndroidBitmap_getInfo(env_, bitmap_, &info) != 0 || AndroidBitmap_lockPixels(env_, bitmap_, &px) != 0) return;
  glBindTexture(GL_TEXTURE_2D, tex_);
  glPixelStorei(GL_UNPACK_ROW_LENGTH, int(info.stride / 4));
  glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, kWidth, kHeight, GL_RGBA, GL_UNSIGNED_BYTE, px);
  glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
  AndroidBitmap_unlockPixels(env_, bitmap_);
}

// ------------------------------------------------------------------ screens

// The menu over a SteamVR game: what the stream does, the headset's picture and sound settings, back to the game.
void Panel::PaintGameMenu() {
  const Strings& t = french_ ? kFr : kEn;
  const PanelModel& m = model_;
  const auto& c = m.ctl;
  Header("NewLink");
  ConnectionChip(c.connected ? c.connected_name : c.last_name, R);

  // The stream in three tiles.
  char v[64], sub[64];
  const float tw = (W - 32) / 3, ty = 122, th = 96;
  struct { const char* label; std::string value, sub; } tiles[3];
  std::snprintf(v, sizeof v, t.per_eye, m.eye_width);
  std::snprintf(sub, sizeof sub, "%.0f Hz", m.fps);
  tiles[0] = {t.picture, v, sub};
  std::snprintf(v, sizeof v, "%.0f Mb/s", m.mbps);
  tiles[1] = {t.bitrate, v, ""};
  std::snprintf(v, sizeof v, "%.1f ms", m.decode_ms);
  tiles[2] = {t.decoding, v, t.per_frame};
  for (int i = 0; i < 3; i++) {
    const float x = L + i * (tw + 16);
    Rect(x, ty, tw, th, 20, kSurface);
    Text(tiles[i].label, x + 22, ty + 34, kSmall, kDim);
    const float vw = Text(tiles[i].value, x + 22, ty + 74, 28, kText, true, 0, tw - 44);
    if (!tiles[i].sub.empty()) Text(tiles[i].sub, x + 34 + vw, ty + 74, kSmall, kDim, false, 0, tw - 56 - vw);
  }

  // Settings, one row each: name (and a note) on the left, the choices on the right.
  // Four rows of 84 pixels, or five of 70 when local dimming is offered.
  const bool five = m.dimming_available;
  const int step = five ? 70 : 84, rh = step - 8, ch = five ? 46 : 56, pad = (rh - ch) / 2;
  Text(t.picture_sound, L, five ? 260 : 268, 22, kText, true);
  const int cx = int(L + 300), cw = int(R - L - 300);
  float y = five ? 278 : 290;
  auto row = [&](const char* name, const char* note) {
    Rect(L, y, W, rh, 20, 0x0AFFFFFF);
    Text(name, L + 24, y + (note ? rh / 2 - 4 : rh / 2 + 8), 21, kText, true);
    if (note) Text(note, L + 24, y + rh / 2 + 20, 15, kDim, false, 0, 270);
  };
  // Post-Sharpening (on the headset, after decoding): Auto (the PC's), then fixed levels.
  {
    row(t.sharpness, m.sharpen_by_runtime ? t.sharpness_runtime : nullptr);
    const int levels[] = {-1, 0, 25, 50, 75, 100};
    std::vector<std::string> labels = {t.auto_, t.off, t.low, t.medium, t.high, t.max};
    std::vector<PanelAction> acts;
    int sel = 0;
    for (int i = 0; i < 6; i++) {
      PanelAction a{PanelAction::kSharpen, {}};
      a.value = levels[i];
      acts.push_back(a);
      if (levels[i] == m.sharpen) sel = i;
    }
    Choices(cx, int(y + pad), cw, ch, labels, sel, acts, !m.sharpen_by_runtime);
    y += step;
  }
  // Colours: Auto (the PC's), natural, vivid, saturated.
  {
    row(t.colors, nullptr);
    std::vector<std::string> labels = {t.auto_, t.natural, t.vivid, t.saturated};
    std::vector<PanelAction> acts;
    for (int i = -1; i <= 2; i++) {
      PanelAction a{PanelAction::kColor, {}};
      a.value = i;
      acts.push_back(a);
    }
    Choices(cx, int(y + pad), cw, ch, labels, std::max(-1, std::min(2, m.color)) + 1, acts);
    y += step;
  }
  // Local dimming: on or off (only on headsets that offer it).
  if (m.dimming_available) {
    row(t.dimming, t.dimming_note);
    PanelAction on{PanelAction::kDimming, {}}, off{PanelAction::kDimming, {}};
    on.value = 1;
    Choices(cx, int(y + pad), cw, ch, {t.on, t.off}, m.dimming ? 0 : 1, {on, off});
    y += step;
  }
  // PC sound: minus, a bar with the level, plus.
  {
    row(t.pc_sound, nullptr);
    PanelAction down{PanelAction::kVolume, {}}, up{PanelAction::kVolume, {}};
    down.value = std::max(0, m.volume - 10);
    up.value = std::min(100, m.volume + 10);
    ButtonAt(cx, int(y + pad), 80, ch, "−", down, false, m.volume > 0);
    ButtonAt(cx + cw - 80, int(y + pad), 80, ch, "+", up, false, m.volume < 100);
    const float bx = cx + 100, bw = cw - 200, by = y + pad + ch / 2.0f - 6;
    Rect(bx, by, bw, 12, 6, 0x1FFFFFFF);
    if (m.volume > 0) Gradient(bx, by, std::max(12.0f, bw * m.volume / 100.0f), 12, 6, kAccent, kAccent2, true);
    char pct[32];
    if (m.volume > 0) std::snprintf(pct, sizeof pct, "%d %%", m.volume);
    else std::snprintf(pct, sizeof pct, "%s", t.muted);
    Text(pct, bx + bw / 2, by - 8, 17, kDim, false, 1);
    y += step;
  }
  // Microphone: on or muted (only when the PC uses it).
  {
    row(t.microphone, m.mic_used ? nullptr : t.mic_unused);
    PanelAction on{PanelAction::kMic, {}}, off{PanelAction::kMic, {}};
    on.value = 1;
    Choices(cx, int(y + pad), cw, ch, {t.on, t.muted}, m.mic ? 0 : 1, {on, off}, m.mic_used);
    y += step;
  }
  Text(t.saved_hint, L, y + 18, 16, kFaint, false, 0, W);

  if (m.vr_activity) ButtonAt(int(L), 668, 320, 64, t.back_home, {PanelAction::kBackHome, {}}, false);
  ButtonAt(int(R) - 280, 668, 280, 64, t.resume, {PanelAction::kResume, {}}, true);
  Footer();
}

// The menu over the PC's desktop.
void Panel::PaintDesktopMenu() {
  const Strings& t = french_ ? kFr : kEn;
  const PanelModel& m = model_;
  const auto& c = m.ctl;
  Header(t.desktop);
  ConnectionChip(c.connected ? c.connected_name : c.last_name, R);
  if (m.desktop_screens > 0) {
    char s[64];
    std::snprintf(s, sizeof s, t.screen_of, m.desktop_screen + 1, m.desktop_screens);
    Text(s, L, 160, 24, kDim);
  }
  const float bw = (W - 40) / 3;
  ButtonAt(int(L), 210, int(bw), 72, t.next_screen, {PanelAction::kNextScreen, {}}, false, m.desktop_screens > 1);
  ButtonAt(int(L + bw + 20), 210, int(bw), 72, t.recenter, {PanelAction::kRecenter, {}}, false);
  ButtonAt(int(L + 2 * (bw + 20)), 210, int(bw), 72, t.quit_desktop, {PanelAction::kQuitDesktop, {}}, false);
  Rect(L, 330, W, 150, 22, kSurface);
  Wrap(t.desktop_controls, L + 28, 378, kBody, 32, W - 56, kDim);
  ButtonAt(int(R) - 280, 668, 280, 64, t.resume, {PanelAction::kResume, {}}, true);
  Footer();
}

// Connected to a PC: what to start (SteamVR or the desktop).
void Panel::PaintHome() {
  const Strings& t = french_ ? kFr : kEn;
  const auto& c = model_.ctl;
  Header("NewLink");
  ButtonAt(int(R) - 220, 46, 220, 48, t.change_pc, {PanelAction::kShowList, {}}, false);
  ConnectionChip(c.connected_name, R - 236);
  Text(t.home_title, L, 172, 28, kText, true);
  const float cw = (W - 24) / 2, cy = 200, ch = 430;
  const int by = int(cy + ch - 96);

  // SteamVR card: the accent, as the main choice.
  Gradient(L, cy, cw, ch, 28, 0x337C95FF, 0x14A78BFA);
  Gradient(L + 32, cy + 32, 64, 64, 18, kAccent, kAccent2);
  Text("VR", L + 64, cy + 74, 24, kInk, true, 1);
  Text(t.steamvr, L + 116, cy + 74, 30, kText, true);
  Wrap(t.steamvr_desc, L + 32, cy + 140, kBody, 31, cw - 64, kDim);
  bool running = c.flags & nlc::kSteamVrRunning;
  bool waiting = c.launch_target == nlc::kSteamVr && c.launch_result < 0 && NowNs() - c.launch_ns < 30000000000;
  bool failed = c.launch_target == nlc::kSteamVr && c.launch_result == nlc::kFailed;
  bool started = c.launch_target == nlc::kSteamVr &&
                 (c.launch_result == nlc::kStarted || c.launch_result == nlc::kAlreadyRunning);
  if (failed) Text(t.steamvr_failed, L + 32, by - 22, kSmall + 1, kWarn, false, 0, cw - 64);
  if (running && !model_.stream_on)
    ButtonAt(int(L + 32), by, int(cw - 64), 64, t.join_steamvr, {PanelAction::kLaunchSteamVr, {}}, true);
  else if (running) ButtonAt(int(L + 32), by, int(cw - 64), 64, t.steamvr_waiting, {}, true, false);
  else if (waiting || (started && NowNs() - c.launch_ns < 60000000000))
    ButtonAt(int(L + 32), by, int(cw - 64), 64, t.starting, {}, true, false);
  else ButtonAt(int(L + 32), by, int(cw - 64), 64, t.start_steamvr, {PanelAction::kLaunchSteamVr, {}}, true);

  // Desktop card.
  const float dx = L + cw + 24;
  Rect(dx, cy, cw, ch, 28, kSurface);
  Rect(dx + 32, cy + 32, 64, 64, 18, 0x26FFFFFF);
  Rect(dx + 46, cy + 48, 36, 24, 4, kText, 3);     // a screen
  Rect(dx + 58, cy + 74, 12, 6, 2, kText);         // its stand
  Text(t.desktop, dx + 116, cy + 74, 30, kText, true, 0, cw - 140);
  Wrap(t.desktop_desc, dx + 32, cy + 140, kBody, 31, cw - 64, kDim);
  const bool d_waiting = c.launch_target == nlc::kDesktop && c.launch_result < 0 && NowNs() - c.launch_ns < 30000000000;
  const bool d_started = c.launch_target == nlc::kDesktop &&
                         (c.launch_result == nlc::kStarted || c.launch_result == nlc::kAlreadyRunning) &&
                         NowNs() - c.launch_ns < 20000000000;
  const bool d_failed = c.launch_target == nlc::kDesktop && c.launch_result == nlc::kFailed;
  const bool d_old = c.launch_target == nlc::kDesktop && c.launch_result == nlc::kUnsupported;
  if (d_old) Text(t.desktop_update, dx + 32, by - 22, kSmall + 1, kWarn, false, 0, cw - 64);
  else if (d_failed) Text(t.desktop_failed, dx + 32, by - 22, kSmall + 1, kWarn, false, 0, cw - 64);
  if (d_waiting || d_started) ButtonAt(int(dx + 32), by, int(cw - 64), 64, t.opening_desktop, {}, true, false);
  else ButtonAt(int(dx + 32), by, int(cw - 64), 64, t.show_desktop, {PanelAction::kLaunchDesktop, {}}, false);

  Text(t.menu_hint_home, L, 676, kSmall, kFaint, false, 0, W);
  Footer();
}

// Not connected: the PCs heard on the network.
void Panel::PaintPcList() {
  const Strings& t = french_ ? kFr : kEn;
  const auto& c = model_.ctl;
  Header(t.choose_pc);
  if (c.pcs.empty()) {
    // Three dots as a quiet "looking" sign.
    for (int i = 0; i < 3; i++) Circle(kWidth / 2.0f - 30 + i * 30, 300, 8, i == 1 ? kAccent2 : 0x66A78BFA);
    Text(t.searching, kWidth / 2.0f, 380, 32, kText, true, 1);
    Wrap(t.searching_hint, L + 160, 430, 22, 32, W - 320, kDim);
  } else {
    Wrap(t.list_hint, L, 148, kBody, 30, W, kDim);
    float y = 196;
    for (size_t i = 0; i < c.pcs.size() && i < 4; i++, y += 120) {
      const auto& p = c.pcs[i];
      if (p.last_used) {
        Gradient(L, y, W, 104, 24, 0x337C95FF, 0x14A78BFA, true);
      } else {
        Rect(L, y, W, 104, 24, kSurface);
      }
      // A screen as the PC's icon.
      Rect(L + 28, y + 30, 52, 36, 6, p.last_used ? kAccent : kDim, 3);
      Rect(L + 46, y + 70, 16, 6, 2, p.last_used ? kAccent : kDim);
      Text(p.name, L + 104, y + 48, 26, kText, true, 0, W - 400);
      std::string sub = p.last_used ? t.last_used : t.available;
      if (p.flags & nlc::kSteamVrRunning) sub += std::string(" · ") + t.steamvr_open;
      Text(sub, L + 104, y + 80, kSmall, kDim, false, 0, W - 400);
      PanelAction a{PanelAction::kChoose, p.id};
      ButtonAt(int(R) - 248, int(y) + 22, 220, 60, t.connect, a, p.last_used);
    }
  }
  Footer();
}

void Panel::Paint() {
  const Strings& t = french_ ? kFr : kEn;
  const PanelModel& m = model_;
  const auto& c = m.ctl;
  buttons_.clear();
  Clear();

  // The window in desktop mode: only a bar under the PC's screen (the rest stays transparent), with a button per PC
  // screen (the one shown highlighted) and one to leave.
  if (m.window && m.desktop) {
    const int y = kHeight - kDesktopBar;
    Gradient(0, float(y), kWidth, kDesktopBar, 0, 0xF2181B3D, 0xF20C0E22);
    const int n = std::min(8, std::max(1, m.desktop_screens));
    const int quit_w = 250, gap = 12, room = kWidth - 24 - quit_w - 24;
    const int bw = std::min(170, (room - (n - 1) * gap) / n);
    for (int i = 0; i < n; i++) {
      char s[32];
      std::snprintf(s, sizeof s, t.screen_n, i + 1);
      PanelAction a{PanelAction::kSelectScreen, {}};
      a.screen = i;
      ButtonAt(24 + i * (bw + gap), y + 10, bw, 52, s, a, i == m.desktop_screen);
    }
    ButtonAt(kWidth - 24 - quit_w, y + 10, quit_w, 52, t.quit_desktop, {PanelAction::kQuitDesktop, {}}, false);
    return;
  }

  Background();

  // The immersive activity before SteamVR's picture arrives.
  if (m.vr_activity && !m.streaming) {
    Header(t.steamvr);
    for (int i = 0; i < 3; i++) Circle(kWidth / 2.0f - 30 + i * 30, 290, 8, i == 1 ? kAccent2 : 0x66A78BFA);
    Text(Format(t.steamvr_connecting, c.connected ? c.connected_name : c.last_name.empty() ? "PC" : c.last_name),
         kWidth / 2.0f, 370, 28, kText, true, 1, W);
    ButtonAt(kWidth / 2 - 200, 480, 400, 64, t.back_home, {PanelAction::kBackHome, {}}, false);
    Footer();
    return;
  }
  if (m.streaming && m.menu_open && m.desktop) { PaintDesktopMenu(); return; }
  if (m.streaming && m.menu_open) { PaintGameMenu(); return; }

  // A PC that is not paired yet: the code to type on it.
  if (c.pairing) {
    Header(Format(t.pair_title, c.pairing_pc));
    std::string spaced = c.pairing_code.substr(0, 3) + " " + c.pairing_code.substr(3);
    Gradient(kWidth / 2.0f - 270, 180, 540, 180, 32, 0x407C95FF, 0x1FA78BFA);
    Text(spaced, kWidth / 2.0f, 304, 96, kText, true, 1);
    Wrap(Format(t.pair_hint, c.pairing_pc), L + 120, 430, 23, 34, W - 240, kDim);
    if (c.pairing_wrong) Text(t.pair_wrong, kWidth / 2.0f, 548, 22, kWarn, false, 1, W);
    ButtonAt(kWidth / 2 - 200, 600, 400, 64, t.other_pc, {PanelAction::kShowList, {}}, false);
    Footer();
    return;
  }

  if (c.connected) { PaintHome(); return; }

  if (c.wanting) {
    bool heard = false;
    for (auto& p : c.pcs) heard |= p.id == c.wanted.id;
    std::string name = c.wanted.name.empty() ? "PC" : c.wanted.name;
    Header("NewLink");
    for (int i = 0; i < 3; i++) Circle(kWidth / 2.0f - 30 + i * 30, 270, 8, i == 1 ? kAccent2 : 0x66A78BFA);
    Text(Format(heard ? t.connecting_to : t.waiting_for, name), kWidth / 2.0f, 350, 36, kText, true, 1, W);
    if (!heard) Text(t.waiting_hint, kWidth / 2.0f, 404, 22, kDim, false, 1, W);
    ButtonAt(kWidth / 2 - 200, 500, 400, 64, t.other_pc, {PanelAction::kShowList, {}}, false);
    Footer();
    return;
  }

  PaintPcList();
}

PanelAction Panel::Update(const PanelModel& m, float u, float v, bool click) {
  model_ = m;
  // What the screen shows, rounded so that the stats repaint about once per second at most.
  char sig[512];
  const auto& c = m.ctl;
  bool waiting_launch = c.launch_target && c.launch_result < 0 && NowNs() - c.launch_ns < 30000000000;
  bool recent_start = c.launch_target && c.launch_result >= 0 && NowNs() - c.launch_ns < 60000000000;
  std::snprintf(sig, sizeof sig, "%d%d%d%d|%s|%s|%u|%d|%d%d|%d|%.0f|%.0f|%.1f|%d%d/%d|%d|%d%d|%d,%d,%d,%d,%d,%d,%d,%d,%d%d",
                m.streaming, m.menu_open, c.connected, c.wanting, c.connected_name.c_str(), c.wanted.name.c_str(),
                c.flags, c.launch_result, waiting_launch, recent_start, m.eye_width, m.fps, m.mbps, m.decode_ms,
                m.desktop, m.desktop_screen, m.desktop_screens, c.launch_target * 2 + m.stream_on, m.window,
                m.vr_activity, m.sharpen, m.pc_sharpen, m.sharpen_by_runtime, m.color, m.pc_color, m.volume, m.mic,
                m.mic_used, m.dimming_available, m.dimming);
  std::string s = sig;
  if (c.pairing) s += "|pair " + c.pairing_pc + c.pairing_code + (c.pairing_wrong ? "!" : "");
  for (auto& p : c.pcs) s += "|" + p.name + (p.last_used ? "*" : "") + std::to_string(p.flags) + std::to_string(p.id[0]);
  signature_ = s;

  cursor_u_ = u;
  cursor_v_ = v;
  int hover = -1;
  float px = u * kWidth, py = v * kHeight;
  for (size_t i = 0; i < buttons_.size(); i++) {
    const Button& b = buttons_[i];
    if (b.enabled && px >= b.x && px < b.x + b.w && py >= b.y && py < b.y + b.h) hover = int(i);
  }
  hover_ = hover;
  PanelAction act;
  if (click && hover >= 0) act = buttons_[size_t(hover)].action;
  if (signature_ != painted_ || hover_ != painted_hover_) {
    Paint();   // may change the buttons; hover is recomputed next frame
    Upload();
    painted_ = signature_;
    painted_hover_ = hover_;
  }
  return act;
}

bool Panel::Hit(float u, float v) const { return u >= 0 && u <= 1 && v >= 0 && v <= 1; }

void Panel::Draw(bool blend) {
  if (blend) {
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);   // Android bitmaps are premultiplied
  } else {
    glDisable(GL_BLEND);
  }
  glUseProgram(program_);
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, tex_);
  glUniform1i(glGetUniformLocation(program_, "tex"), 0);
  bool on = cursor_shown_ && cursor_u_ >= 0 && cursor_u_ <= 1 && cursor_v_ >= 0 && cursor_v_ <= 1;
  glUniform2f(glGetUniformLocation(program_, "cursor"), on ? cursor_u_ * kWidth : -1.0f, on ? cursor_v_ * kHeight : -1.0f);
  glBindVertexArray(vao_);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  glDisable(GL_BLEND);
}
