// NewLink headset app (prototype): receives the PC's video stream (one hardware-decoded picture per eye), shows it
// with OpenXR at the pose it was rendered with (the runtime reprojects it to the current head pose), and sends the
// head and controller tracking back to the PC. Native activity, OpenGL ES 3, no Java code.
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>  // after gl3.h, which defines the GL types
#include <android/hardware_buffer.h>
#include <android/log.h>
#include <android_native_app_glue.h>
#include <jni.h>
#include <sys/system_properties.h>

#define XR_USE_PLATFORM_ANDROID
#define XR_USE_GRAPHICS_API_OPENGL_ES
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <unistd.h>
#include <ctime>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "audio.h"
#include "body_face.h"
#include "control.h"
#include "menu_settings.h"
#include "telemetry.h"
#include "wifi_lock.h"
#include "decoder.h"
#include "net.h"
#include "panel.h"
#include "scene.h"
#include "shared.h"
#include "xr_vendor.h"

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "NewLink", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "NewLink", __VA_ARGS__)

namespace {

bool XrOk(XrResult r, const char* what) {
  if (XR_SUCCEEDED(r)) return true;
  LOGE("%s failed: %d", what, int(r));
  return false;
}

int64_t NowNs() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return int64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

// Pose helpers (quaternion x y z w).
XrQuaternionf Mul(const XrQuaternionf& a, const XrQuaternionf& b) {
  return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
          a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
XrVector3f Rotate(const XrQuaternionf& q, const XrVector3f& v) {
  XrQuaternionf p{v.x, v.y, v.z, 0}, c{-q.x, -q.y, -q.z, q.w};
  XrQuaternionf r = Mul(Mul(q, p), c);
  return {r.x, r.y, r.z};
}
XrPosef Compose(const XrPosef& a, const XrPosef& b) {  // b expressed in a's frame
  XrVector3f t = Rotate(a.orientation, b.position);
  return {Mul(a.orientation, b.orientation), {a.position.x + t.x, a.position.y + t.y, a.position.z + t.z}};
}
void PutPose(float* out, const XrPosef& p) {
  out[0] = p.orientation.x; out[1] = p.orientation.y; out[2] = p.orientation.z; out[3] = p.orientation.w;
  out[4] = p.position.x; out[5] = p.position.y; out[6] = p.position.z;
}
XrPosef GetPose(const float* in) { return {{in[0], in[1], in[2], in[3]}, {in[4], in[5], in[6]}}; }

// Android permissions through JNI (a native activity has no Java code of its own).
constexpr const char* kMicPermission = "android.permission.RECORD_AUDIO";
// How far the shader's sharpened edges may overshoot the range of their four neighbours, times that range. 0 clamps
// them inside it (no halo, but fine detail barely gains contrast); a quarter was the sharpest without visible halos.
constexpr float kSharpOvershoot = 0.25f;
// PICO protects its face and eye data with these (dangerous, asked like the microphone); other headsets ignore them.
constexpr const char* kPicoFacePermission = "com.picovr.permission.FACE_TRACKING";
constexpr const char* kPicoEyePermission = "com.picovr.permission.EYE_TRACKING";
// Meta's (Quest Pro face cameras and eye tracker), runtime permissions too.
constexpr const char* kMetaFacePermission = "com.oculus.permission.FACE_TRACKING";
constexpr const char* kMetaEyePermission = "com.oculus.permission.EYE_TRACKING";
bool HasPermission(JNIEnv* env, jobject activity, const char* name) {
  jclass cls = env->GetObjectClass(activity);
  jmethodID check = env->GetMethodID(cls, "checkSelfPermission", "(Ljava/lang/String;)I");
  jstring p = env->NewStringUTF(name);
  bool ok = check && env->CallIntMethod(activity, check, p) == 0;  // PackageManager.PERMISSION_GRANTED
  env->DeleteLocalRef(p);
  env->DeleteLocalRef(cls);
  if (env->ExceptionCheck()) env->ExceptionClear();
  return ok;
}
bool HasMicPermission(JNIEnv* env, jobject activity) { return HasPermission(env, activity, kMicPermission); }
// Asks for those of `names` not granted yet, in one request (the headset shows one dialog after the other).
void RequestPermissions(JNIEnv* env, jobject activity, std::initializer_list<const char*> names) {
  std::vector<const char*> missing;
  for (const char* n : names)
    if (!HasPermission(env, activity, n)) missing.push_back(n);
  if (missing.empty()) return;
  jclass cls = env->GetObjectClass(activity);
  jmethodID req = env->GetMethodID(cls, "requestPermissions", "([Ljava/lang/String;I)V");
  jclass str = env->FindClass("java/lang/String");
  jobjectArray arr = env->NewObjectArray(jsize(missing.size()), str, nullptr);
  for (size_t i = 0; i < missing.size(); i++) {
    jstring p = env->NewStringUTF(missing[i]);
    env->SetObjectArrayElement(arr, jsize(i), p);
    env->DeleteLocalRef(p);
    LOGI("asking for %s", missing[i]);
  }
  if (req) env->CallVoidMethod(activity, req, arr, 1);
  if (env->ExceptionCheck()) env->ExceptionClear();
  env->DeleteLocalRef(arr);
  env->DeleteLocalRef(str);
  env->DeleteLocalRef(cls);
}

const char* kVs = R"(#version 300 es
out vec2 uv;
void main() {
  vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
  uv = vec2(p.x, 1.0 - p.y);   // picture row 0 is the top, GL's y = 0 is the bottom
  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
})";
// The decoded picture holds sRGB-encoded values and the swapchain is sRGB: decode to linear, the GPU re-encodes.
//
// Upscaling (when the PC encodes smaller than it renders): an edge-adaptive filter in the family of AMD FSR 1 (EASU)
// and Qualcomm SGSR, written for NewLink. Twelve picture pixels around the output point are weighted with a
// Lanczos-2 like kernel that is stretched along the local edge and kept narrow across it: edges stay sharp instead of
// the blur of a plain bilinear upscale, flat areas stay smooth, and the result is clamped to the four nearest pixels
// so the kernel's negative lobe does not ring.
// Built twice: without UPSCALE (one or five taps, mediump) and with it (twelve taps, highp positions). One program
// holding both paths cost three times the GPU time even when the upscaling branch was not taken.
const char* kFsHeader = "#version 300 es\n#extension GL_OES_EGL_image_external_essl3 : require\n";
const char* kFsBody = R"(
#ifdef UPSCALE
precision highp float;
#else
precision mediump float;
#endif
uniform samplerExternalOES tex;
uniform vec2 texel;    // size of one picture pixel in uv
uniform float sharp;   // 0: off; sharpening strength otherwise (0..1)
uniform float sharp_over;   // how far sharpened edges may overshoot their neighbours' range, times that range
// Edge compression (nl_protocol.h, EdgeWarp): h, k, q, 1 / r; k = 0 when the picture is not warped.
uniform highp vec4 warp;
// Its centre zone (foveated encoding, 0.5 0.5 otherwise) and the border density e.
uniform highp vec3 fovea;
uniform float tint;   // test: > 0 tints the sharp centre zone green and outlines it (debug.newlink.fovea_tint)
uniform int color_mode;   // nl_protocol.h, ColorMode
uniform float saturation;  // saturated mode: factor on the HSV saturation (PICO's: 1.4)
// highp: at mediump (16-bit floats on Adreno) a coordinate between 0.5 and 1 moves in steps of 1/2048, a third of a
// pixel of a 1472 px picture and more than a pixel of a 2208 px one. Each screen pixel then sampled between two
// picture pixels, or skipped one: the whole picture came out blurred.
in highp vec2 uv;
out vec4 color;

// Where a point of the full picture lies in the edge-compressed picture, per axis, the centre zone at c
// (EdgeWarp::Forward).
highp float Warp1(highp float x, highp float c) {
  highp float h = warp.x, k = warp.y, e = fovea.z;
  highp float s = x < c ? -1.0 : 1.0;
  highp float q = (e * k - k) / (2.0 * ((s > 0.0 ? 1.0 - c : c) - h));
  highp float d = abs(x - c), t = max(d - h, 0.0);
  highp float g = k * min(d, h) + k * t + q * t * t;
  return (k * h + k * (c - h) * (1.0 + e) * 0.5 + s * g) * warp.w;
}
highp vec2 Warp(highp vec2 p) { return warp.y > 0.0 ? vec2(Warp1(p.x, fovea.x), Warp1(p.y, fovea.y)) : p; }

#ifdef UPSCALE
float Luma(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }

// Lanczos-2 approximation on the squared distance (as in EASU). The window ends at d2 = 1 / lobe: lobe 0.5 keeps
// almost no negative lobe (soft), lobe 0.25 the full one (sharp).
float Kernel(float d2, float lobe) {
  d2 = min(d2, 1.0 / lobe);
  float a = 0.4 * d2 - 1.0, b = lobe * d2 - 1.0;
  return (25.0 / 16.0 * a * a - (25.0 / 16.0 - 1.0)) * (b * b);
}

vec3 Upscale() {
  vec2 src = uv / texel - 0.5;           // position in picture pixels, pixel centres on integers
  vec2 base = floor(src), f = src - base;
  vec2 uv0 = (base + 0.5) * texel;
  // 4 x 4 neighbourhood without the corners: rows y = -1..2, columns x = -1..2.
  vec3 c[12];
  vec2 o[12];
  int k = 0;
  for (int y = -1; y <= 2; y++)
    for (int x = -1; x <= 2; x++) {
      if ((x == -1 || x == 2) && (y == -1 || y == 2)) continue;
      o[k] = vec2(float(x), float(y));
      c[k] = texture(tex, uv0 + o[k] * texel).rgb;
      k++;
    }
  // Index map: row -1: 0 (0,-1) 1 (1,-1); row 0: 2 (-1,0) 3 (0,0) 4 (1,0) 5 (2,0);
  //            row 1: 6 (-1,1) 7 (0,1) 8 (1,1) 9 (2,1); row 2: 10 (0,2) 11 (1,2).
  float l[12];
  for (int i = 0; i < 12; i++) l[i] = Luma(c[i]);
  // Luma gradient at the output point: central differences at the four nearest pixels, blended bilinearly.
  vec2 g00 = vec2(l[4] - l[2], l[7] - l[0]);
  vec2 g10 = vec2(l[5] - l[3], l[8] - l[1]);
  vec2 g01 = vec2(l[8] - l[6], l[10] - l[3]);
  vec2 g11 = vec2(l[9] - l[7], l[11] - l[4]);
  vec2 g = mix(mix(g00, g10, f.x), mix(g01, g11, f.x), f.y);
  float len = length(g);
  vec2 dir = len > 1e-4 ? g / len : vec2(1.0, 0.0);
  // Edge strength relative to the local contrast: 0 on flat areas, 1 on a clean edge.
  float mn = min(min(l[3], l[4]), min(l[7], l[8])), mx = max(max(l[3], l[4]), max(l[7], l[8]));
  float edge = clamp(len / max(mx - mn + 0.02, 0.04), 0.0, 1.0);
  edge *= edge;
  float stretch = 1.0 + edge;            // along the edge the kernel widens up to 2x
  float lobe = mix(0.5, mix(0.35, 0.22, sharp), edge);   // sharper across clean edges
  vec3 sum = vec3(0.0);
  float wsum = 0.0;
  for (int i = 0; i < 12; i++) {
    vec2 d = o[i] - f;
    float across = dot(d, dir), along = dot(d, vec2(-dir.y, dir.x)) / stretch;
    float w = Kernel(across * across + along * along, lobe);
    sum += c[i] * w;
    wsum += w;
  }
  vec3 r = sum / max(wsum, 1e-4);
  vec3 cmin = min(min(c[3], c[4]), min(c[7], c[8])), cmax = max(max(c[3], c[4]), max(c[7], c[8]));
  return clamp(r, cmin, cmax);
}
#endif

vec3 Sharpen(vec3 c, highp vec2 uv, float strength) {
  // Contrast-adaptive sharpening (after AMD FidelityFX CAS) on the brightness only: the four neighbours are
  // subtracted with a weight that shrinks where the local contrast is already high. The change in brightness is then
  // added to the three channels alike, so colours keep their hue and saturation (sharpening each channel on its own
  // shifted them). Tiny contrasts are left alone: on a video they are mostly the codec's noise and blocks, which
  // sharpening turned into sparkles. Nothing goes past the neighbours' range, so edges get no halo.
  const vec3 kY = vec3(0.299, 0.587, 0.114);
  float yc = dot(c, kY);
  float yn = dot(texture(tex, uv + vec2(0.0, -texel.y)).rgb, kY), ys = dot(texture(tex, uv + vec2(0.0, texel.y)).rgb, kY);
  float yw = dot(texture(tex, uv + vec2(-texel.x, 0.0)).rgb, kY), ye = dot(texture(tex, uv + vec2(texel.x, 0.0)).rgb, kY);
  float mn = min(yc, min(min(yn, ys), min(yw, ye))), mx = max(yc, max(max(yn, ys), max(yw, ye)));
  float amp = sqrt(clamp(min(mn, 1.0 - mx) / max(mx, 1e-4), 0.0, 1.0));
  float k = -amp * (0.2 * sqrt(strength));   // 0.2 at full strength (CAS's maximum), about 0.16 at 65 %
  float over = sharp_over * (mx - mn);
  float y = clamp((yc + k * (yn + ys + yw + ye)) / (1.0 + 4.0 * k), mn - over, mx + over);
  // 2/255 .. 8/255 of local contrast, and none in the darkest areas (below about 10 % brightness), where the codec's
  // blocks and banding are all there is to sharpen.
  float gate = smoothstep(0.008, 0.03, mx - mn) * smoothstep(0.04, 0.12, mx);
  return clamp(c + vec3((y - yc) * gate), 0.0, 1.0);
}

// sRGB-encoded to linear light.
vec3 Linear(vec3 c) { return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(0.04045, c)); }

// Saturated mode: gamma 0.9, then the HSV saturation times 1.4, on the encoded colours.
vec3 Saturate(vec3 c) {
  c = pow(max(c, vec3(0.0)), vec3(0.9));
  float mx = max(c.r, max(c.g, c.b)), mn = min(c.r, min(c.g, c.b));
  if (mx <= 0.0) return c;
  float s = min((mx - mn) / mx * saturation, 1.0);   // new saturation
  // Scaling the distance to the maximum keeps hue and value: the minimum lands at mx * (1 - s).
  float d = mx - mn;
  return d > 0.0 ? mx - (mx - c) * (mx * s / d) : c;
}

// Vivid mode: the linear colours through a gamut-stretching matrix (rows sum to 1, so greys stay grey).
const mat3 kVivid = mat3(1.34358, -0.0653, 0.00282,     // columns: what red, green and blue contribute
                         -0.28218, 1.07579, -0.0196,
                         -0.0614, -0.01049, 1.01678);

void main() {
#ifdef UPSCALE
  vec3 c = Upscale();
#else
  highp vec2 at = Warp(uv);
  vec3 c = texture(tex, at).rgb;
  // Full strength in the middle, none towards the borders: there the lens and the compositor shrink the picture the
  // most, and the detail the sharpening adds turns into sparkling pixels (seen at the top of the view on a PICO 4
  // Pro), where the lens blurs anyway.
  highp vec2 d = abs(uv - 0.5) * 2.0;
  float s = sharp * (1.0 - smoothstep(0.55, 0.85, max(d.x, d.y)));
  if (warp.y > 0.0) {
    // Outside the edge compression's sharp zone one encoded pixel covers several screen pixels: sharpening there only
    // brings out the codec's noise and blocks (and the borders are meant to be soft), so it fades out past the zone.
    highp vec2 z = abs(uv - fovea.xy) - vec2(warp.x);
    s *= 1.0 - smoothstep(0.0, 0.05, max(z.x, z.y));
  }
  if (s > 0.0) c = Sharpen(c, at, s);
#endif
  if (color_mode == 2) c = Saturate(c);
  vec3 l = Linear(c);
  if (color_mode == 1) l = max(kVivid * l, vec3(0.0));
  if (tint > 0.0 && warp.y > 0.0) {
    // The edge compression's sharp zone: |uv - c| < h on both axes (full-picture coordinates), a thin outline at its
    // border.
    highp vec2 z = abs(uv - fovea.xy) - vec2(warp.x);
    if (max(z.x, z.y) < 0.0) l = mix(l, vec3(0.0, 0.6, 0.15), tint);
    if (abs(max(z.x, z.y)) < 0.0025) l = vec3(0.0, 1.0, 0.2);
  }
  color = vec4(l, 1.0);
})";

struct Swapchain {
  XrSwapchain handle = XR_NULL_HANDLE;
  int width = 0, height = 0;
  std::vector<XrSwapchainImageOpenGLESKHR> images;
  std::vector<GLuint> fbos;
};

struct EyeVideo {
  AImage* image = nullptr;     // picture being shown
  FramePose pose;
  EGLImageKHR egl_image = EGL_NO_IMAGE_KHR;
  GLuint texture = 0;
};

// A picture replaced by a newer one, kept until the GPU has finished the draws that read it: handed back to the
// decoder earlier, it could be overwritten by the next decoded picture while a frame still samples it (tearing).
struct RetiredVideo {
  AImage* image = nullptr;
  EGLImageKHR egl_image = EGL_NO_IMAGE_KHR;
  GLsync fence = nullptr;      // signalled once every GPU command issued before the replacement has run
};

class App {
 public:
  explicit App(android_app* a) : app_(a) {}
  bool Init();
  void Run();
  void Shutdown();

 private:
  bool InitEgl();
  bool InitXr();
  void FillCapabilities();
  void InitActions();
  bool MakeSwapchain(Swapchain& sc, int w, int h);
  bool CreateSwapchains(int w, int h);
  void DestroySwapchains();
  void PollXrEvents();
  void Frame();
  void ApplyPendingConfig();
  void UpdateVideoPair();
  bool UpdateVideo(int eye, uint32_t min_frame, uint32_t keep);
  void ReleaseVideo(int eye);
  void RetireVideo(int eye);     // ReleaseVideo once the GPU is done with the picture
  void ReapRetired(bool wait);   // gives back the retired pictures the GPU is done with (all of them with wait)
  std::vector<RetiredVideo> retired_;
  nlp::Tracking ReadTracking(XrTime target, XrTime display, const XrSpaceLocation& head, const XrSpaceVelocity& head_vel);
  void UpdatePrediction(const XrFrameState& fs);
  bool UpdatePanel(nlp::Tracking& t, const XrSpaceLocation& head, bool streaming);
  void PlacePanel(const XrPosef& head);
  // The menu's sound settings take effect at once; picture settings are read where the video is drawn.
  void ApplyMenuSettings() {
    audio_out_.volume = menu_settings_.volume;
    mic_muted_ = !menu_settings_.mic;
  }
  // The volume and microphone come from the PC app too (kAudioSettings, applied by Frame) and go back when the menu
  // changes them, so both show the same.
  std::atomic<bool> pc_audio_pending_{false};
  std::atomic<int> pc_audio_volume_{100};
  std::atomic<bool> pc_audio_mic_{true};
  void SendAudioSettings(bool by_user) {
    const nlp::AudioSettings a{uint32_t(menu_settings_.volume), menu_settings_.mic ? 1u : 0u, by_user ? uint32_t(nlp::kAudioByUser) : 0u};
    net_.Send(nlp::kAudioSettings, &a, sizeof a);
  }
  void SaveMenuSettings() {
    ApplyMenuSettings();
    if (!menu_settings_.Save(menu_settings_path_)) LOGE("menu settings: could not save %s", menu_settings_path_.c_str());
    LOGI("menu settings: sharpen %d, colour %d, volume %d%%, microphone %s, local dimming %s", menu_settings_.sharpen,
         menu_settings_.color, menu_settings_.volume, menu_settings_.mic ? "on" : "muted",
         menu_settings_.dimming ? "on" : "off");
  }
  bool UpdateTriggers(const nlp::Tracking& t);   // picks the ray's hand; true: that hand's trigger was just pressed
  // Where the ray of a controller meets a quad (pose, size in metres): u, v from its top-left, and the distance.
  static bool RayHit(const nlp::ControllerState& c, const XrPosef& quad, float w, float h, float* u, float* v,
                     float* dist);
  void SetRay(const nlp::ControllerState& c, float dist);
  // Desktop mode (StreamConfig.mode == kModeDesktop): the PC's screen on a virtual screen, the ray as its mouse.
  bool Desktop() const { return cfg_.mode == nlp::kModeDesktop; }
  void PlaceDesktop(const XrPosef& head);
  void UpdateDesktopPointer(const nlp::Tracking& t, float dt);
  void DrawDesktop();
  void SendInfoIfChanged(const XrView* views, const XrFrameState& fs);
  void OnMessage(uint8_t type, const uint8_t* data, size_t size);
  void SendStats();
  void UpdateAudio();
  // The stream connection (Net): opened when the user picks SteamVR or the desktop on the home screen, so that a
  // running SteamVR does not take the headset over as soon as the app starts; closed again when the desktop is left.
  void StartStream();
  void StopStream();
  void StopAudio();   // PC sound and microphone off now (UpdateAudio only runs every 250 ms)
  bool stream_on_ = false, desktop_asked_ = false;
  bool stream_paused_ = false;   // closed because the app left VR: opened again when the session runs

  android_app* app_;
  // EGL / GL
  EGLDisplay display_ = EGL_NO_DISPLAY;
  EGLConfig egl_config_ = nullptr;
  EGLContext context_ = EGL_NO_CONTEXT;
  EGLSurface surface_ = EGL_NO_SURFACE;
  PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC eglGetNativeClientBufferANDROID_ = nullptr;
  PFNEGLCREATEIMAGEKHRPROC eglCreateImageKHR_ = nullptr;
  PFNEGLDESTROYIMAGEKHRPROC eglDestroyImageKHR_ = nullptr;
  PFNGLEGLIMAGETARGETTEXTURE2DOESPROC glEGLImageTargetTexture2DOES_ = nullptr;
  GLuint program_ = 0, upscale_program_ = 0, vao_ = 0;
  // OpenXR
  XrInstance instance_ = XR_NULL_HANDLE;
  XrSystemId system_ = XR_NULL_SYSTEM_ID;
  XrSession session_ = XR_NULL_HANDLE;
  XrSpace base_space_ = XR_NULL_HANDLE, view_space_ = XR_NULL_HANDLE;
  XrSessionState state_ = XR_SESSION_STATE_UNKNOWN;
  bool session_running_ = false, quit_ = false;
  nlv::XrSupport xr_;              // vendor extensions the runtime offers (xr_vendor.h)
  nlc::Capabilities caps_{};       // sent to the PC app over the control channel (nl_control.h)
  uint32_t layer_fx_ = 2;          // 0 none, 1 normal, 2 quality super-sampling and sharpening of the video
  int64_t layer_fx_read_ns_ = 0;
  // Our own sharpening, percent: the PC's (StreamConfig.sharpen), else 50; `setprop debug.newlink.sharpen 0..100`
  // overrides it.
  uint32_t sharpen_ = 100;
  // The strength drawn, eased towards sharpen_ over about a third of a second: a new menu choice fades in instead of
  // jumping, so the codec's noise does not flare up at once.
  float sharp_shown_ = 1.0f;
  uint32_t pc_sharpen_ = 100;        // what the PC asks for (StreamConfig.sharpen), shown as "Auto" in the menu
  bool sharpen_by_runtime_ = false;  // PICO's super resolution runs on the video: our shader does not sharpen
  // The SteamVR menu's settings (menu_settings.h), loaded at start and saved when the menu changes one.
  MenuSettings menu_settings_;
  std::string menu_settings_path_;
  std::atomic<bool> mic_muted_{false};
  uint32_t keep_frames_ = 1;       // pictures allowed to wait (jitter buffer), `setprop debug.newlink.keep 0..3`
  // Pose prediction: the tracking sent to the PC is predicted for the time its picture will be on screen, the
  // display time plus the measured pipeline latency (`setprop debug.newlink.predict 0..150`, % of that latency).
  uint32_t predict_pct_ = 100;
  // `setprop debug.newlink.upscale 1`: edge-adaptive upscaling instead of plain bilinear. Off by default: the first
  // version took 53 ms of GPU per frame at 2208 px (twelve samples of the YUV picture per pixel) and dropped to 18 fps.
  bool upscale_on_ = false;
  // PICO's compositor super resolution (XR_PICO_layer_settings, the one PICO Connect uses): when the PC sends a picture
  // smaller than its render (StreamConfig.output_size), the swapchain keeps the decoded size and the compositor
  // upscales it with Snapdragon Game Super Resolution on the way to the display. The PC app's video tab chooses
  // (StreamConfig.super_resolution), `setprop debug.newlink.sr 0|1|2` overrides it: off, GSR, NGSR (PICO's neural
  // variant, default). NGSR drew text about 40 % sharper than GSR at the same 1472 px
  // (VRChat, 2026-12-03), steady in still and moving views, and cost the compositor less (2.5 ms against 3.7).
  uint32_t pico_sr_ = 2;
  bool PicoSuperResolution() const { return xr_.pico_layer_settings && pico_sr_ != 0; }
  // Whether the video layer gets PICO's super resolution: any picture shown at its decoded size, smaller than the PC's
  // render or not, and edge compression once our shader has expanded it to the full output_size, as PICO Connect
  // does (1472 px decoded into 2208 px eye buffers). On a full-size 2208 px picture it still redraws edges and
  // textures: the compositor's GPU time rose from 1.6 to 3.9 ms (NGSR) and fine detail about 2.5 times (VRChat,
  // 2026-12-03). On edge compression at 1472 px it came closest to PICO Connect's 1472 px of every variant compared
  // (VRChat, 2026-12-05). The runtime drops it silently when the app's own GPU frame grows (our shader's sharpening
  // took it from 5 to 6.6 ms): the PC sharpens instead (kInfoSharpenOnPc). `setprop debug.newlink.sr_up 0` (read at
  // stream start) leaves the expanded picture without it, for comparisons.
  bool sr_expanded_ = true;
  bool PicoSrOnVideo() const {
    if (!PicoSuperResolution()) return false;
    if (warp_.on) return sr_expanded_ && swapchains_[0].width > int(cfg_.width);
    return swapchains_[0].width == int(cfg_.width);
  }
  // Meta's compositor sharpens the video itself (XR_FB_composition_layer_settings, layer_fx_; its "quality" mode is
  // Meta Quest Super Resolution). Our shader would sharpen the same picture a second time and add to the app's GPU
  // frame, so the PC sharpens before encoding instead, as under PICO's super resolution.
  bool MetaFilterOnVideo() const { return xr_.fb_layer_settings && layer_fx_ != 0; }
  bool RuntimeSharpens() const { return PicoSuperResolution() || MetaFilterOnVideo(); }
  // Edge compression of the current stream (StreamConfig.warp_*): the shader undoes it into an output_size swapchain.
  nlp::EdgeWarp warp_;
  int64_t latency_ns_ = 0;         // measured: display time of a picture minus the time its pose was sampled
  int64_t horizon_ns_ = 0;         // how far ahead of the display time the sent pose is
  uint32_t last_shown_frame_ = 0;
  // Per second: largest difference between the pose a shown picture was rendered for and the head pose when it is
  // on screen (what the runtime has to reproject), and the largest jump of the head between two display frames.
  float miss_mm_ = 0, miss_deg_ = 0, head_turn_deg_ = 0;
  XrQuaternionf last_head_q_{0, 0, 0, 1};
  uint32_t empty_ = 0;
  // Display frames where one eye's next picture was decoded and the other's not yet: both keep the previous one,
  // since two eyes showing different moments look torn as soon as the picture moves (turning with the stick).
  uint32_t eye_wait_ = 0;
  bool pair_eyes_ = true;
  std::vector<uint32_t> queued_[2], both_;   // UpdateVideoPair's lists, kept to avoid allocating every frame
  std::atomic<uint32_t> key_asked_{0};
  uint32_t head_untracked_ = 0, head_rot_untracked_ = 0;
  float head_jump_mm_ = 0;
  XrVector3f last_head_{};
  bool have_last_head_ = false;
  PFN_xrRequestDisplayRefreshRateFB xrRequestDisplayRefreshRateFB_ = nullptr;
  void SetColorSpace();
  int64_t swapchain_format_ = 0;
  uint32_t rec_width_ = 1920, rec_height_ = 1920;
  Swapchain swapchains_[2];
  // Controllers
  XrActionSet action_set_ = XR_NULL_HANDLE;
  XrPath hand_path_[2] = {};
  XrAction a_grip_pose_ = XR_NULL_HANDLE, a_aim_pose_ = XR_NULL_HANDLE, a_trigger_ = XR_NULL_HANDLE,
           a_squeeze_ = XR_NULL_HANDLE, a_stick_ = XR_NULL_HANDLE, a_stick_click_ = XR_NULL_HANDLE,
           a_stick_touch_ = XR_NULL_HANDLE, a_trigger_touch_ = XR_NULL_HANDLE, a_btn_a_ = XR_NULL_HANDLE,
           a_btn_b_ = XR_NULL_HANDLE, a_menu_ = XR_NULL_HANDLE, a_haptic_ = XR_NULL_HANDLE;
  XrSpace grip_space_[2] = {}, aim_space_[2] = {};
  // Eye gaze (XR_EXT_eye_gaze_interaction), for the foveated encoding: sent while the PC asks (kTrackGaze). Kept in an
  // action set of its own, made only when the last stream asked for the gaze (GazeFile): the controllers' set stays
  // exactly as it was without the foveated encoder. Action sets are attached once per session, so a change applies at
  // the app's next start.
  bool has_eye_gaze_ = false;
  XrActionSet gaze_set_ = XR_NULL_HANDLE;
  XrAction a_gaze_ = XR_NULL_HANDLE;
  std::string GazeFile() const {
    return std::string(app_->activity->internalDataPath ? app_->activity->internalDataPath : ".") + "/gaze-wanted";
  }
  void RememberGazeWanted(uint32_t tracking);
  XrSpace gaze_space_ = XR_NULL_HANDLE;
  int gaze_log_state_ = -100;
  uint32_t gaze_log_n_ = 0;
  uint32_t fovea_tint_ = 0;   // test tint of the sharp zone, percent (debug.newlink.fovea_tint)
  uint32_t gaze_gain_ = 100;     // percent on the eye-look weights' reach (debug.newlink.gaze_gain)
  bool look_init_ = false;
  float look_x_ = 0, look_y_ = 0;   // smoothed eye-look weights
  void SendGaze(XrTime time);
  // Development test, without a PC: `setprop debug.newlink.tracking <TrackingFlags>` runs the face, eye and hand
  // trackers as a stream would ask, and logs what they give once per second. 0 or unset: off.
  void TestTracking(XrTime time);
  int64_t test_tracking_read_ns_ = 0, test_tracking_log_ns_ = 0;
  uint32_t test_tracking_ = 0;
  // Stream
  Net net_;
  std::string device_name_;
  std::mutex cfg_mu_;
  bool cfg_pending_ = false;
  nlp::StreamConfig cfg_{}, pending_cfg_{};
  std::atomic<bool> video_ready_{false};
  std::mutex dec_mu_;            // held by the network thread while it feeds the decoders
  Decoder decoders_[2];
  EyeVideo video_[2];
  std::mutex haptic_mu_;
  std::vector<nlp::Haptics> haptics_;
  nlp::HeadsetInfo sent_info_{};
  bool info_sent_ = false;
  std::atomic<bool> resend_info_{false};
  float refresh_hz_ = 72;
  // Audio
  JNIEnv* env_ = nullptr;
  std::mutex audio_mu_;
  AudioOut audio_out_;
  Microphone mic_;
  std::atomic<uint32_t> want_audio_{0};   // nlp::AudioFlags asked by the PC (0 when disconnected)
  uint32_t audio_state_ = 0;              // flags currently applied
  bool mic_permission_asked_ = false;
  uint32_t mic_seq_ = 0;
  int64_t last_audio_check_ns_ = 0;
  // Panel (PC list, home screen, menu over the game) and its surroundings
  Control& control_ = SharedControl();   // the process's control channel, shared with the window
  DeviceTelemetry device_;        // battery, thermal state, Wi-Fi (telemetry.h), sent with the stream statistics
  nlw::WifiLock wifi_lock_;       // low-latency Wi-Fi while a PC is connected (wifi_lock.h)
  float display_hz_ = 0;
  Panel panel_;
  Scene scene_;
  BodyFace body_face_;   // face and body tracking for the PC (StreamConfig.tracking)
  std::atomic<int64_t> tracking_request_{-1};   // kTrackingRequest not applied yet (-1: none)
  bool panel_ok_ = false, panel_shown_ = false, menu_open_ = false;
  Swapchain panel_sc_;
  XrPosef panel_pose_{{0, 0, 0, 1}, {0, 1.5f, -2}};
  int ray_hand_ = 1;              // hand whose ray points at the panel (the last one that pressed its trigger)
  bool ray_hit_ = false;
  XrVector3f ray_from_{}, ray_to_{};
  bool trigger_down_[2] = {};
  bool menu_was_ = false, menu_consumed_ = false;
  int64_t menu_down_ns_ = 0, menu_forward_until_ns_ = 0;
  float stat_mbps_ = 0, stat_decode_ms_ = 0;
  // Desktop mode
  Swapchain desktop_sc_;
  XrPosef desktop_pose_{{0, 0, 0, 1}, {0, 1.5f, -2}};
  bool desktop_placed_ = false, recenter_desktop_ = false;
  static constexpr float kDesktopMetersWide = 2.2f;
  std::mutex desktop_mu_;
  nlp::DesktopInfo desktop_info_{};
  nlp::Pointer pointer_sent_{-1, -1, 0, 0, 0};
  float wheel_acc_ = 0, hwheel_acc_ = 0;
  bool left_held_back_ = false;   // a trigger press that only moved the ray to this hand: no click until released
  int64_t last_frame_ns_ = 0;
  Swapchain ray_sc_[2];           // the ray over the virtual screen, transparent elsewhere
  XrPosef ray_eye_[2] = {};
  XrFovf ray_fov_[2] = {};
  // Statistics
  std::atomic<uint32_t> frames_received_{0};
  uint32_t frames_shown_ = 0, last_decoded_ = 0, last_decoded_left_ = 0;
  double slack_sum_ = 0, slack_min_ = 1e9;
  std::vector<float> slacks_;
  int slack_n_ = 0;
  uint64_t last_decode_ns_ = 0, last_bytes_ = 0;
  int64_t last_stats_ns_ = 0;
  int64_t last_key_request_ns_ = 0;   // network thread
};

bool App::InitEgl() {
  display_ = eglGetDisplay(EGL_DEFAULT_DISPLAY);
  if (!eglInitialize(display_, nullptr, nullptr)) return false;
  const EGLint attribs[] = {EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE};
  EGLint n = 0;
  if (!eglChooseConfig(display_, attribs, &egl_config_, 1, &n) || n < 1) return false;
  const EGLint ctx_attribs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
  context_ = eglCreateContext(display_, egl_config_, EGL_NO_CONTEXT, ctx_attribs);
  const EGLint pb[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
  surface_ = eglCreatePbufferSurface(display_, egl_config_, pb);
  if (context_ == EGL_NO_CONTEXT || !eglMakeCurrent(display_, surface_, surface_, context_)) return false;
  eglGetNativeClientBufferANDROID_ =
      reinterpret_cast<PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC>(eglGetProcAddress("eglGetNativeClientBufferANDROID"));
  eglCreateImageKHR_ = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(eglGetProcAddress("eglCreateImageKHR"));
  eglDestroyImageKHR_ = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
  glEGLImageTargetTexture2DOES_ =
      reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(eglGetProcAddress("glEGLImageTargetTexture2DOES"));
  if (!eglGetNativeClientBufferANDROID_ || !eglCreateImageKHR_ || !glEGLImageTargetTexture2DOES_) return false;

  auto compile = [](GLenum type, const char* src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
      char log[1024];
      glGetShaderInfoLog(s, sizeof log, nullptr, log);
      LOGE("shader: %s", log);
    }
    return s;
  };
  auto link = [&](bool upscale) {
    std::string fs = std::string(kFsHeader) + (upscale ? "#define UPSCALE 1\n" : "") + kFsBody;
    GLuint p = glCreateProgram();
    glAttachShader(p, compile(GL_VERTEX_SHADER, kVs));
    glAttachShader(p, compile(GL_FRAGMENT_SHADER, fs.c_str()));
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    return ok ? p : 0u;
  };
  program_ = link(false);
  upscale_program_ = link(true);
  if (!program_) return false;
  if (!upscale_program_) LOGE("upscaling shader failed: pictures are shown with plain filtering");
  glGenVertexArrays(1, &vao_);
  for (auto& v : video_) glGenTextures(1, &v.texture);
  return true;
}

// The rest of the capabilities, once the session exists (refresh rates need it). The runtime and extension parts were
// filled while the instance was created.
void App::FillCapabilities() {
  caps_.version = 1;
  caps_.app_version_code = kAppVersionCode;
  std::snprintf(caps_.app_version, sizeof caps_.app_version, "%s", kAppVersionName);
  char prop[PROP_VALUE_MAX] = {};
  __system_property_get("ro.product.manufacturer", prop);
  std::snprintf(caps_.manufacturer, sizeof caps_.manufacturer, "%s", prop);
  prop[0] = 0;
  __system_property_get("ro.product.model", prop);
  std::snprintf(caps_.model, sizeof caps_.model, "%s", prop);
  caps_.recommended_width = rec_width_;
  caps_.recommended_height = rec_height_;
  caps_.codecs = kDecoderCodecs;
  PFN_xrEnumerateDisplayRefreshRatesFB rates = nullptr;
  if (xr_.refresh_rate)
    xrGetInstanceProcAddr(instance_, "xrEnumerateDisplayRefreshRatesFB", reinterpret_cast<PFN_xrVoidFunction*>(&rates));
  uint32_t n = 0;
  if (rates && XR_SUCCEEDED(rates(session_, 0, &n, nullptr)) && n) {
    std::vector<float> r(n);
    if (XR_SUCCEEDED(rates(session_, n, &n, r.data()))) {
      caps_.refresh_count = std::min<uint32_t>(n, 8);
      for (uint32_t i = 0; i < caps_.refresh_count; i++) caps_.refresh_rates[i] = r[i];
    }
  }
  LOGI("capabilities: %s %s, runtime %s, system %s, features 0x%llx, %u refresh rates", caps_.manufacturer, caps_.model,
       caps_.runtime, caps_.system, static_cast<unsigned long long>(caps_.features), caps_.refresh_count);
}

// The PC encodes BT.709 (sRGB primaries). Runtimes with XR_FB_color_space are told so, and convert to their panel:
// without it, a wide-gamut panel such as the Quest Pro's may show the picture with stretched, over-saturated
// colours. The colour modes (natural, vivid, saturated) then look the same on every headset.
// `setprop debug.newlink.colorspace <n>` picks another one (XrColorSpaceFB: 0 unmanaged, 1 Rec.2020, 2 Rec.709,
// 3 Rift CV1, 4 Rift S, 5 Quest, 6 P3, 7 Adobe RGB) to compare.
void App::SetColorSpace() {
  if (!xr_.color_space) return;
  XrSystemColorSpacePropertiesFB native{XR_TYPE_SYSTEM_COLOR_SPACE_PROPERTIES_FB};
  XrSystemProperties sp{XR_TYPE_SYSTEM_PROPERTIES, &native};
  xrGetSystemProperties(instance_, system_, &sp);
  PFN_xrEnumerateColorSpacesFB enumerate = nullptr;
  PFN_xrSetColorSpaceFB set = nullptr;
  xrGetInstanceProcAddr(instance_, "xrEnumerateColorSpacesFB", reinterpret_cast<PFN_xrVoidFunction*>(&enumerate));
  xrGetInstanceProcAddr(instance_, "xrSetColorSpaceFB", reinterpret_cast<PFN_xrVoidFunction*>(&set));
  if (!enumerate || !set) return;
  uint32_t n = 0;
  std::vector<XrColorSpaceFB> spaces;
  if (XR_SUCCEEDED(enumerate(session_, 0, &n, nullptr)) && n) {
    spaces.resize(n);
    if (XR_FAILED(enumerate(session_, n, &n, spaces.data()))) spaces.clear();
  }
  XrColorSpaceFB want = XR_COLOR_SPACE_REC709_FB;
  char p[PROP_VALUE_MAX];
  if (__system_property_get("debug.newlink.colorspace", p) > 0) want = static_cast<XrColorSpaceFB>(std::atoi(p));
  bool listed = false;
  for (auto s : spaces) listed = listed || s == want;
  const XrResult r = listed ? set(session_, want) : XR_ERROR_VALIDATION_FAILURE;
  LOGI("colour space: panel %d, %u offered, using %d (%s)", int(native.colorSpace), n, int(want),
       XR_SUCCEEDED(r) ? "set" : listed ? "refused" : "not offered");
}

bool App::InitXr() {
  PFN_xrInitializeLoaderKHR init_loader = nullptr;
  xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR", reinterpret_cast<PFN_xrVoidFunction*>(&init_loader));
  if (!init_loader) return false;
  XrLoaderInitInfoAndroidKHR li{XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR};
  li.applicationVM = app_->activity->vm;
  li.applicationContext = app_->activity->clazz;
  if (!XrOk(init_loader(reinterpret_cast<XrLoaderInitInfoBaseHeaderKHR*>(&li)), "xrInitializeLoaderKHR")) return false;
  LOGI("PICO API class: %s", nlv::MarkPicoApiClass(li) ? "marked" : "not available");

  uint32_t n = 0;
  xrEnumerateInstanceExtensionProperties(nullptr, 0, &n, nullptr);
  std::vector<XrExtensionProperties> exts(n, {XR_TYPE_EXTENSION_PROPERTIES});
  xrEnumerateInstanceExtensionProperties(nullptr, n, &n, exts.data());
  std::vector<const char*> enable = {XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME, XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME};
  std::string list;
  for (auto& e : exts) list += std::string(e.extensionName) + " ";
  xr_ = nlv::PickExtensions(exts, &enable);
  // What this app does with the stream, whatever the runtime.
  caps_.features = xr_.features | nlc::kFeatEdgeWarp | nlc::kFeatColorModes | nlc::kFeatAudioOut | nlc::kFeatMicrophone |
                   nlc::kFeatSharpen | nlc::kFeatSaturation |
                   (xr_.pico_layer_settings ? nlc::kFeatSuperResolution : 0) | nlc::kFeatAudioSettings;
  body_face_.PickExtensions(exts, &enable);
  for (auto& e : exts)
    if (!std::strcmp(e.extensionName, XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME)) {
      bool added = false;
      for (const char* n : enable) added = added || !std::strcmp(n, XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME);
      if (!added) enable.push_back(XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME);
      has_eye_gaze_ = true;   // confirmed below, from the system's properties
    }
  // Logged in pieces: Android cuts log lines at about 4 KB, and the list is longer.
  for (size_t i = 0; i < list.size(); i += 900) LOGI("OpenXR extensions: %s", list.substr(i, 900).c_str());
  LOGI("PICO layer settings (super resolution): %s", xr_.pico_layer_settings ? "yes" : "no");

  XrInstanceCreateInfoAndroidKHR android_info{XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR};
  android_info.applicationVM = app_->activity->vm;
  android_info.applicationActivity = app_->activity->clazz;
  XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
  ci.next = &android_info;
  std::strcpy(ci.applicationInfo.applicationName, "NewLink");
  ci.applicationInfo.applicationVersion = 1;
  std::strcpy(ci.applicationInfo.engineName, "NewLink");
  ci.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 34);
  ci.enabledExtensionCount = uint32_t(enable.size());
  ci.enabledExtensionNames = enable.data();
  if (!XrOk(xrCreateInstance(&ci, &instance_), "xrCreateInstance")) return false;
  XrInstanceProperties ip{XR_TYPE_INSTANCE_PROPERTIES};
  xrGetInstanceProperties(instance_, &ip);
  LOGI("runtime: %s %u.%u.%u", ip.runtimeName, XR_VERSION_MAJOR(ip.runtimeVersion), XR_VERSION_MINOR(ip.runtimeVersion),
       XR_VERSION_PATCH(ip.runtimeVersion));
  std::snprintf(caps_.runtime, sizeof caps_.runtime, "%s", ip.runtimeName);
  caps_.runtime_major = uint16_t(XR_VERSION_MAJOR(ip.runtimeVersion));
  caps_.runtime_minor = uint16_t(XR_VERSION_MINOR(ip.runtimeVersion));
  caps_.runtime_patch = uint32_t(XR_VERSION_PATCH(ip.runtimeVersion));

  XrSystemGetInfo sg{XR_TYPE_SYSTEM_GET_INFO};
  sg.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
  if (!XrOk(xrGetSystem(instance_, &sg, &system_), "xrGetSystem")) return false;
  XrSystemEyeGazeInteractionPropertiesEXT gaze_props{XR_TYPE_SYSTEM_EYE_GAZE_INTERACTION_PROPERTIES_EXT};
  XrSystemProperties sp{XR_TYPE_SYSTEM_PROPERTIES, has_eye_gaze_ ? &gaze_props : nullptr};
  if (XR_SUCCEEDED(xrGetSystemProperties(instance_, system_, &sp))) {
    std::snprintf(caps_.system, sizeof caps_.system, "%s", sp.systemName);
    caps_.vendor_id = sp.vendorId;
  }
  has_eye_gaze_ = has_eye_gaze_ && gaze_props.supportsEyeGazeInteraction;
  LOGI("eye gaze: %s", has_eye_gaze_ ? "yes" : "no");
  PFN_xrGetOpenGLESGraphicsRequirementsKHR gles_req = nullptr;
  xrGetInstanceProcAddr(instance_, "xrGetOpenGLESGraphicsRequirementsKHR", reinterpret_cast<PFN_xrVoidFunction*>(&gles_req));
  XrGraphicsRequirementsOpenGLESKHR req{XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_ES_KHR};
  if (!gles_req || !XrOk(gles_req(instance_, system_, &req), "xrGetOpenGLESGraphicsRequirementsKHR")) return false;
  if (xr_.refresh_rate)
    xrGetInstanceProcAddr(instance_, "xrRequestDisplayRefreshRateFB",
                          reinterpret_cast<PFN_xrVoidFunction*>(&xrRequestDisplayRefreshRateFB_));

  uint32_t vn = 0;
  xrEnumerateViewConfigurationViews(instance_, system_, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &vn, nullptr);
  std::vector<XrViewConfigurationView> vcv(vn, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
  xrEnumerateViewConfigurationViews(instance_, system_, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, vn, &vn, vcv.data());
  if (vn >= 1) {
    rec_width_ = vcv[0].recommendedImageRectWidth;
    rec_height_ = vcv[0].recommendedImageRectHeight;
  }
  LOGI("recommended size per eye %ux%u", rec_width_, rec_height_);

  if (!InitEgl()) {
    LOGE("EGL / GL setup failed");
    return false;
  }
  XrGraphicsBindingOpenGLESAndroidKHR gb{XR_TYPE_GRAPHICS_BINDING_OPENGL_ES_ANDROID_KHR};
  gb.display = display_;
  gb.config = egl_config_;
  gb.context = context_;
  XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO};
  sci.next = &gb;
  sci.systemId = system_;
  if (!XrOk(xrCreateSession(instance_, &sci, &session_), "xrCreateSession")) return false;
  SetColorSpace();
  body_face_.Init(instance_, session_, nlv::PicoRuntimeGetProcAddr());
  if (body_face_.body_available()) caps_.features |= nlc::kFeatBodyTrackingBd;
  if (body_face_.pico_face_available()) caps_.features |= nlc::kFeatFaceTrackingPico;
  if (!body_face_.fb_face_available()) caps_.features &= ~nlc::kFeatFaceTrackingFb;   // listed but not usable
  if (body_face_.fb_eyes_available()) caps_.features |= nlc::kFeatEyeGaze;
  if (!body_face_.hands_available()) caps_.features &= ~nlc::kFeatHandTracking;   // listed but not usable
  FillCapabilities();

  uint32_t sn = 0;
  xrEnumerateReferenceSpaces(session_, 0, &sn, nullptr);
  std::vector<XrReferenceSpaceType> spaces(sn);
  xrEnumerateReferenceSpaces(session_, sn, &sn, spaces.data());
  XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
  rs.poseInReferenceSpace.orientation.w = 1;
  rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
  for (auto s : spaces)
    if (s == XR_REFERENCE_SPACE_TYPE_STAGE) rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_STAGE;  // floor level, like SteamVR
  LOGI("base space: %s", rs.referenceSpaceType == XR_REFERENCE_SPACE_TYPE_STAGE ? "stage" : "local");
  if (!XrOk(xrCreateReferenceSpace(session_, &rs, &base_space_), "base space")) return false;
  rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
  if (!XrOk(xrCreateReferenceSpace(session_, &rs, &view_space_), "view space")) return false;

  uint32_t fn = 0;
  xrEnumerateSwapchainFormats(session_, 0, &fn, nullptr);
  std::vector<int64_t> formats(fn);
  xrEnumerateSwapchainFormats(session_, fn, &fn, formats.data());
  swapchain_format_ = fn ? formats[0] : GL_SRGB8_ALPHA8;
  for (auto f : formats)
    if (f == GL_SRGB8_ALPHA8) swapchain_format_ = f;
  InitActions();
  return CreateSwapchains(int(rec_width_), int(rec_height_));
}

void App::InitActions() {
  XrActionSetCreateInfo asi{XR_TYPE_ACTION_SET_CREATE_INFO};
  std::strcpy(asi.actionSetName, "newlink");
  std::strcpy(asi.localizedActionSetName, "NewLink");
  if (!XrOk(xrCreateActionSet(instance_, &asi, &action_set_), "xrCreateActionSet")) return;
  xrStringToPath(instance_, "/user/hand/left", &hand_path_[0]);
  xrStringToPath(instance_, "/user/hand/right", &hand_path_[1]);
  auto make = [&](XrAction* a, const char* name, XrActionType type) {
    XrActionCreateInfo ai{XR_TYPE_ACTION_CREATE_INFO};
    ai.actionType = type;
    std::strcpy(ai.actionName, name);
    std::strcpy(ai.localizedActionName, name);
    ai.countSubactionPaths = 2;
    ai.subactionPaths = hand_path_;
    XrOk(xrCreateAction(action_set_, &ai, a), name);
  };
  make(&a_grip_pose_, "grip_pose", XR_ACTION_TYPE_POSE_INPUT);
  make(&a_aim_pose_, "aim_pose", XR_ACTION_TYPE_POSE_INPUT);
  make(&a_trigger_, "trigger", XR_ACTION_TYPE_FLOAT_INPUT);
  make(&a_squeeze_, "squeeze", XR_ACTION_TYPE_FLOAT_INPUT);
  make(&a_stick_, "stick", XR_ACTION_TYPE_VECTOR2F_INPUT);
  make(&a_stick_click_, "stick_click", XR_ACTION_TYPE_BOOLEAN_INPUT);
  make(&a_stick_touch_, "stick_touch", XR_ACTION_TYPE_BOOLEAN_INPUT);
  make(&a_trigger_touch_, "trigger_touch", XR_ACTION_TYPE_BOOLEAN_INPUT);
  make(&a_btn_a_, "button_a", XR_ACTION_TYPE_BOOLEAN_INPUT);
  make(&a_btn_b_, "button_b", XR_ACTION_TYPE_BOOLEAN_INPUT);
  make(&a_menu_, "menu", XR_ACTION_TYPE_BOOLEAN_INPUT);
  make(&a_haptic_, "haptic", XR_ACTION_TYPE_VIBRATION_OUTPUT);

  auto suggest = [&](const char* profile, bool menu_right) {
    std::vector<XrActionSuggestedBinding> b;
    auto add = [&](XrAction a, const char* path) {
      XrPath p;
      if (XR_SUCCEEDED(xrStringToPath(instance_, path, &p))) b.push_back({a, p});
    };
    for (const char* h : {"left", "right"}) {
      std::string u = std::string("/user/hand/") + h;
      bool left = h[0] == 'l';
      add(a_grip_pose_, (u + "/input/grip/pose").c_str());
      add(a_aim_pose_, (u + "/input/aim/pose").c_str());
      add(a_trigger_, (u + "/input/trigger/value").c_str());
      add(a_trigger_touch_, (u + "/input/trigger/touch").c_str());
      add(a_squeeze_, (u + "/input/squeeze/value").c_str());
      add(a_stick_, (u + "/input/thumbstick").c_str());
      add(a_stick_click_, (u + "/input/thumbstick/click").c_str());
      add(a_stick_touch_, (u + "/input/thumbstick/touch").c_str());
      add(a_btn_a_, (u + (left ? "/input/x/click" : "/input/a/click")).c_str());
      add(a_btn_b_, (u + (left ? "/input/y/click" : "/input/b/click")).c_str());
      if (left || menu_right) add(a_menu_, (u + "/input/menu/click").c_str());
      add(a_haptic_, (u + "/output/haptic").c_str());
    }
    XrPath pp;
    xrStringToPath(instance_, profile, &pp);
    XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    sb.interactionProfile = pp;
    sb.countSuggestedBindings = uint32_t(b.size());
    sb.suggestedBindings = b.data();
    XrResult r = xrSuggestInteractionProfileBindings(instance_, &sb);
    LOGI("bindings for %s: %d", profile, int(r));
  };
  for (const auto& p : nlv::ControllerProfiles(xr_)) suggest(p.path, p.menu_right);
  const bool gaze_wanted = has_eye_gaze_ && access(GazeFile().c_str(), F_OK) == 0;
  LOGI("eye gaze action: %s", gaze_wanted ? "made (foveated encoder)" : has_eye_gaze_ ? "not made (foveated encoder off)" : "unavailable");
  XrActionSetCreateInfo gsi{XR_TYPE_ACTION_SET_CREATE_INFO};
  std::strcpy(gsi.actionSetName, "newlink_gaze");
  std::strcpy(gsi.localizedActionSetName, "NewLink gaze");
  if (gaze_wanted && XrOk(xrCreateActionSet(instance_, &gsi, &gaze_set_), "gaze action set")) {
    // Its own set and profile, on /user/eyes_ext: the controllers' bindings stay as they are.
    XrActionCreateInfo ai{XR_TYPE_ACTION_CREATE_INFO};
    ai.actionType = XR_ACTION_TYPE_POSE_INPUT;
    std::strcpy(ai.actionName, "eye_gaze");
    std::strcpy(ai.localizedActionName, "Eye gaze");
    XrPath profile, path;
    if (XrOk(xrCreateAction(gaze_set_, &ai, &a_gaze_), "eye gaze action") &&
        XR_SUCCEEDED(xrStringToPath(instance_, "/interaction_profiles/ext/eye_gaze_interaction", &profile)) &&
        XR_SUCCEEDED(xrStringToPath(instance_, "/user/eyes_ext/input/gaze_ext/pose", &path))) {
      XrActionSuggestedBinding b{a_gaze_, path};
      XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
      sb.interactionProfile = profile;
      sb.countSuggestedBindings = 1;
      sb.suggestedBindings = &b;
      LOGI("bindings for eye gaze: %d", int(xrSuggestInteractionProfileBindings(instance_, &sb)));
      XrActionSpaceCreateInfo sc{XR_TYPE_ACTION_SPACE_CREATE_INFO};
      sc.action = a_gaze_;
      sc.poseInActionSpace.orientation.w = 1;
      xrCreateActionSpace(session_, &sc, &gaze_space_);
    }
  }

  for (int h = 0; h < 2; h++) {
    XrActionSpaceCreateInfo sc{XR_TYPE_ACTION_SPACE_CREATE_INFO};
    sc.subactionPath = hand_path_[h];
    sc.poseInActionSpace.orientation.w = 1;
    sc.action = a_grip_pose_;
    xrCreateActionSpace(session_, &sc, &grip_space_[h]);
    sc.action = a_aim_pose_;
    xrCreateActionSpace(session_, &sc, &aim_space_[h]);
  }
  XrActionSet sets[2] = {action_set_, gaze_set_};
  XrSessionActionSetsAttachInfo at{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
  at.countActionSets = gaze_set_ ? 2 : 1;
  at.actionSets = sets;
  XrOk(xrAttachSessionActionSets(session_, &at), "xrAttachSessionActionSets");
}

// The PC wants the gaze (foveated encoder) or not: remembered for the next start, when the gaze action set is made.
void App::RememberGazeWanted(uint32_t tracking) {
  if (!has_eye_gaze_) return;
  const bool want = (tracking & nlp::kTrackGaze) != 0, have = access(GazeFile().c_str(), F_OK) == 0;
  if (want == have) return;
  if (want) {
    if (FILE* f = std::fopen(GazeFile().c_str(), "w")) std::fclose(f);
  } else {
    std::remove(GazeFile().c_str());
  }
  LOGI("eye gaze %s from the next start (foveated encoder %s)", want ? "on" : "off", want ? "on" : "off");
}

// Where the eyes look for the frame at `time`, in the head's space: the PC moves the sharp zone of the edge
// compression there. Sent even when the eyes are not tracked (flags 0), so the PC knows to wait rather than give up.
// Sources, best first:
//   - XR_EXT_eye_gaze_interaction, when the runtime tracks it (orientation tracked bit: Meta Quest Pro, ...);
//   - Meta's per-eye tracker (XR_FB_eye_tracking_social), both eyes averaged: works at once, without the gaze action
//     set, so without restarting the app;
//   - PICO's face data: its eye-look weights (EyeLookUp/Down/In/Out of each eye), from the eye tracker. On a PICO 4
//     Pro the EXT gaze is only a fixed placeholder (identity, valid but never tracked), while these weights follow
//     the eyes. Works without the gaze action set, so without restarting the app.
void App::SendGaze(XrTime time) {
  nlp::Gaze g{};
  g.time = time;
  int source = 0;
  XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
  if (gaze_space_) {
    XrActionStatePose st{XR_TYPE_ACTION_STATE_POSE};
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = a_gaze_;
    constexpr XrSpaceLocationFlags kOk = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT;
    if (XR_SUCCEEDED(xrGetActionStatePose(session_, &gi, &st)) && st.isActive &&
        XR_SUCCEEDED(xrLocateSpace(gaze_space_, view_space_, time, &loc)) && (loc.locationFlags & kOk) == kOk) {
      // The gaze looks along the pose's -z.
      const XrQuaternionf& q = loc.pose.orientation;
      g.dir[0] = -2 * (q.x * q.z + q.w * q.y);
      g.dir[1] = -2 * (q.y * q.z - q.w * q.x);
      g.dir[2] = -(1 - 2 * (q.x * q.x + q.y * q.y));
      g.flags = 1;
      source = 1;
    }
  }
  if (!source && body_face_.ReadEyeGaze(view_space_, time, g.dir)) {
    g.flags = 1;
    source = 3;
  }
  float lx, ly;
  if (!source && body_face_.ReadEyeLook(&lx, &ly)) {
    // The weights rarely reach 1 (about 0.5 looking well aside): weight 1 taken as 55 degrees sideways, 50 up or down,
    // which lets the zone reach the edges of the view. `setprop debug.newlink.gaze_gain <percent>` scales both.
    // PICO renews them some 6 times a second: followed smoothly (time constant 60 ms) rather than in jumps.
    const float gain = gaze_gain_ / 100.0f;
    const float tx = std::max(-1.2f, std::min(1.2f, lx * gain)), ty = std::max(-1.2f, std::min(1.2f, ly * gain));
    const float a = look_init_ ? 1.0f - std::exp(-1.0f / (std::max(30.0f, refresh_hz_) * 0.06f)) : 1.0f;
    look_init_ = true;
    look_x_ += (tx - look_x_) * a;
    look_y_ += (ty - look_y_) * a;
    const float yaw = look_x_ * 0.96f, pitch = look_y_ * 0.87f;
    g.dir[0] = std::sin(yaw) * std::cos(pitch);
    g.dir[1] = std::sin(pitch);
    g.dir[2] = -std::cos(yaw) * std::cos(pitch);
    g.flags = 1;
    source = 2;
  }
  if (source != gaze_log_state_) {
    gaze_log_state_ = source;
    LOGI("eye gaze: from %s", source == 1 ? "the OpenXR eye gaze" : source == 2 ? "PICO's eye-look weights"
                              : source == 3 ? "Meta's eye tracker" : "nowhere (not tracked)");
  }
  if (source && ++gaze_log_n_ % 900 == 0) LOGI("eye gaze: direction %.3f %.3f %.3f", g.dir[0], g.dir[1], g.dir[2]);
  net_.Send(nlp::kGaze, &g, sizeof g);
}

void App::TestTracking(XrTime time) {
  const int64_t now = NowNs();
  if (now - test_tracking_read_ns_ > 1000000000) {
    test_tracking_read_ns_ = now;
    char p[PROP_VALUE_MAX] = "";
    const uint32_t want = __system_property_get("debug.newlink.tracking", p) > 0 ? uint32_t(std::atoi(p)) : 0u;
    if (want != test_tracking_) LOGI("test tracking: flags 0x%x", want);
    // Applied again each second: the trackers stop with the session, and Configure only starts what is missing.
    if (want || want != test_tracking_) body_face_.Configure(want);
    test_tracking_ = want;
  }
  if (!test_tracking_) return;
  nlp::Face face;
  const bool got_face = body_face_.ReadFace(view_space_, time, &face);
  float gaze[3];
  const bool got_gaze = body_face_.ReadEyeGaze(view_space_, time, gaze);
  nlp::Hands hands;
  const bool got_hands = body_face_.ReadHands(base_space_, time, &hands);
  if (now - test_tracking_log_ns_ < 1000000000) return;
  test_tracking_log_ns_ = now;
  if (got_face)
    LOGI("test tracking: face source %u flags 0x%x, w[0..5] %.2f %.2f %.2f %.2f %.2f %.2f, eyes L %.2f %.2f %.2f R %.2f %.2f %.2f",
         face.source, face.flags, face.weights[0], face.weights[1], face.weights[2], face.weights[3], face.weights[4],
         face.weights[5], face.eye_dir[0][0], face.eye_dir[0][1], face.eye_dir[0][2], face.eye_dir[1][0],
         face.eye_dir[1][1], face.eye_dir[1][2]);
  if (got_gaze) LOGI("test tracking: gaze %.3f %.3f %.3f", gaze[0], gaze[1], gaze[2]);
  if (got_hands)
    LOGI("test tracking: hands L %u R %u, right index tip %.3f %.3f %.3f", hands.flags[0], hands.flags[1],
         hands.joints[1][XR_HAND_JOINT_INDEX_TIP_EXT].pose[4], hands.joints[1][XR_HAND_JOINT_INDEX_TIP_EXT].pose[5],
         hands.joints[1][XR_HAND_JOINT_INDEX_TIP_EXT].pose[6]);
}

bool App::MakeSwapchain(Swapchain& sc, int w, int h) {
  {
    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    ci.format = swapchain_format_;
    ci.sampleCount = 1;
    ci.width = uint32_t(w);
    ci.height = uint32_t(h);
    ci.faceCount = ci.arraySize = ci.mipCount = 1;
    if (!XrOk(xrCreateSwapchain(session_, &ci, &sc.handle), "xrCreateSwapchain")) return false;
    sc.width = w;
    sc.height = h;
    uint32_t n = 0;
    xrEnumerateSwapchainImages(sc.handle, 0, &n, nullptr);
    sc.images.assign(n, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
    xrEnumerateSwapchainImages(sc.handle, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(sc.images.data()));
    sc.fbos.assign(n, 0);
    glGenFramebuffers(GLsizei(n), sc.fbos.data());
    for (uint32_t i = 0; i < n; i++) {
      glBindFramebuffer(GL_FRAMEBUFFER, sc.fbos[i]);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, sc.images[i].image, 0);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
  }
  return true;
}

bool App::CreateSwapchains(int w, int h) {
  DestroySwapchains();
  for (auto& sc : swapchains_)
    if (!MakeSwapchain(sc, w, h)) return false;
  LOGI("swapchains %dx%d", w, h);
  return true;
}

void App::DestroySwapchains() {
  for (auto& sc : swapchains_) {
    if (!sc.fbos.empty()) glDeleteFramebuffers(GLsizei(sc.fbos.size()), sc.fbos.data());
    if (sc.handle) xrDestroySwapchain(sc.handle);
    sc = Swapchain{};
  }
}

void App::ReleaseVideo(int eye) {
  EyeVideo& v = video_[eye];
  if (v.egl_image != EGL_NO_IMAGE_KHR) eglDestroyImageKHR_(display_, v.egl_image);
  v.egl_image = EGL_NO_IMAGE_KHR;
  if (v.image) AImage_delete(v.image);
  v.image = nullptr;
}

void App::RetireVideo(int eye) {
  EyeVideo& v = video_[eye];
  if (!v.image) return ReleaseVideo(eye);
  RetiredVideo r;
  r.image = v.image;
  r.egl_image = v.egl_image;
  r.fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
  glFlush();
  if (!r.fence) glFinish();   // no fence: wait here rather than tear
  retired_.push_back(r);
  v.image = nullptr;
  v.egl_image = EGL_NO_IMAGE_KHR;
}

void App::ReapRetired(bool wait) {
  for (size_t i = 0; i < retired_.size();) {
    RetiredVideo& r = retired_[i];
    if (r.fence) {
      GLenum s = glClientWaitSync(r.fence, GL_SYNC_FLUSH_COMMANDS_BIT, wait ? 100000000 : 0);
      if (!wait && s == GL_TIMEOUT_EXPIRED) { i++; continue; }
      glDeleteSync(r.fence);
    }
    if (r.egl_image != EGL_NO_IMAGE_KHR) eglDestroyImageKHR_(display_, r.egl_image);
    if (r.image) AImage_delete(r.image);
    retired_.erase(retired_.begin() + long(i));
  }
}

// Once per display frame. The two eyes are decoded separately and their pictures of one frame are ready a few
// milliseconds apart: switching each eye as soon as its own picture is there shows the left eye one moment and the
// right eye the previous one for a display frame, which looks like tearing when the whole picture moves (turning
// with the stick: reprojection follows the head, not the game's turn). Both eyes therefore switch together, to a
// frame both have decoded.
void App::UpdateVideoPair() {
  const bool shown = video_[0].image && video_[1].image;
  if (!pair_eyes_) {
    // Previous behaviour: each eye on its own, never going back behind the frame the other one shows.
    for (int e = 0; e < 2; e++) {
      const EyeVideo& other = video_[1 - e];
      uint32_t min_frame = other.image ? other.pose.frame : 0;
      if (video_[e].image && int32_t(video_[e].pose.frame + 1 - min_frame) > 0) min_frame = video_[e].pose.frame + 1;
      if (!UpdateVideo(e, min_frame, keep_frames_) && e == 0 && video_[0].image) empty_++;
    }
    return;
  }
  decoders_[0].Queued(&queued_[0]);
  decoders_[1].Queued(&queued_[1]);
  const uint32_t after = shown ? video_[0].pose.frame : 0;
  both_.clear();
  for (uint32_t f : queued_[0])
    if ((!shown || int32_t(f - after) > 0) && std::find(queued_[1].begin(), queued_[1].end(), f) != queued_[1].end())
      both_.push_back(f);
  if (both_.empty()) {
    if (shown) {
      empty_++;
      if (!queued_[0].empty() || !queued_[1].empty()) eye_wait_++;
    }
    // A decoder that lost a picture for good (decode error) leaves frames only one eye has: once one queue is full,
    // the older pictures there are of no use and the next common frame follows; nothing else to do now.
    return;
  }
  // Like AcquireNext's jitter buffer: at most `keep` common frames left waiting behind the one shown.
  const size_t pick = both_.size() > size_t(keep_frames_) + 1 ? both_.size() - keep_frames_ - 1 : 0;
  const uint32_t target = both_[pick];
  for (int e = 0; e < 2; e++) UpdateVideo(e, target, 64);
}

bool App::UpdateVideo(int eye, uint32_t min_frame, uint32_t keep) {
  FramePose pose;
  AImage* img = decoders_[eye].AcquireNext(&pose, min_frame, keep);
  if (!img) return false;
  AHardwareBuffer* hb = nullptr;
  if (AImage_getHardwareBuffer(img, &hb) != AMEDIA_OK || !hb) {
    AImage_delete(img);
    return false;
  }
  EGLClientBuffer cb = eglGetNativeClientBufferANDROID_(hb);
  const EGLint attrs[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
  EGLImageKHR ei = eglCreateImageKHR_(display_, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, cb, attrs);
  if (ei == EGL_NO_IMAGE_KHR) {
    AImage_delete(img);
    return false;
  }
  RetireVideo(eye);   // the previous picture goes back to the decoder once the GPU has finished reading it
  EyeVideo& v = video_[eye];
  v.image = img;
  v.egl_image = ei;
  v.pose = pose;
  glBindTexture(GL_TEXTURE_EXTERNAL_OES, v.texture);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glEGLImageTargetTexture2DOES_(GL_TEXTURE_EXTERNAL_OES, ei);
  if (eye == 0) {
    frames_shown_++;
    if (pose.ready_ns) {
      double slack = double(NowNs() - pose.ready_ns) / 1e6;
      slack_sum_ += slack;
      slack_n_++;
      slacks_.push_back(float(slack));
      if (slack < slack_min_) slack_min_ = slack;
    }
  }
  return true;
}

void App::ApplyPendingConfig() {
  nlp::StreamConfig c;
  {
    std::lock_guard<std::mutex> l(cfg_mu_);
    if (!cfg_pending_) return;
    cfg_pending_ = false;
    c = pending_cfg_;
  }
  video_ready_ = false;
  std::lock_guard<std::mutex> l(dec_mu_);
  ReapRetired(true);   // their buffers belong to the decoders' image readers
  for (int e = 0; e < 2; e++) {
    ReleaseVideo(e);
    decoders_[e].Stop();
  }
  LOGI("stream: codec %u, %ux%u per eye, %.0f fps, %u kb/s, sharpening %d%%", c.codec, c.width, c.height, c.fps,
       c.bitrate_kbps, c.sharpen ? int(c.sharpen) - 1 : -1);
  if (c.width == 0 || c.height == 0 || c.width > 8192 || c.height > 8192) return;
  if (c.mode == nlp::kModeDesktop) {
    // One picture, the PC's screen, drawn into the virtual screen's own swapchain; the eyes keep theirs for the room.
    if (int(c.width) != desktop_sc_.width || int(c.height) != desktop_sc_.height) {
      if (desktop_sc_.handle) {
        for (GLuint f : desktop_sc_.fbos) glDeleteFramebuffers(1, &f);
        xrDestroySwapchain(desktop_sc_.handle);
        desktop_sc_ = Swapchain{};
      }
      MakeSwapchain(desktop_sc_, int(c.width), int(c.height));
    }
    if (cfg_.mode != nlp::kModeDesktop) desktop_placed_ = false;   // entering desktop mode: in front of the user
    warp_ = nlp::EdgeWarp{};
    LOGI("desktop: %ux%u, %.0f fps", c.width, c.height, c.fps);
    bool ok = decoders_[0].Start(c.codec, int(c.width), int(c.height), c.fps);
    cfg_ = c;
    want_audio_ = c.audio;
    pointer_sent_ = nlp::Pointer{-1, -1, 0, 0, 0};
    video_ready_ = ok;
    if (ok) net_.Send(nlp::kKeyFrameRequest, nullptr, 0);
    return;
  }
  // A picture smaller than the PC's render (output_size) is upscaled: by PICO's compositor when it offers super
  // resolution (the swapchain then keeps the decoded size), else by our shader into an output_size swapchain.
  {
    char p[PROP_VALUE_MAX] = "";
    // The PC's choice (kSrOff, kSrGsr, kSrNgsr), NGSR when it sends none.
    pico_sr_ = c.super_resolution >= nlp::kSrOff && c.super_resolution <= nlp::kSrNgsr ? c.super_resolution - 1 : 2;
    if (__system_property_get("debug.newlink.sr", p) > 0 && p[0] >= '0' && p[0] <= '2') pico_sr_ = uint32_t(p[0] - '0');
    sr_expanded_ = !(__system_property_get("debug.newlink.sr_up", p) > 0 && p[0] == '0');
  }
  LOGI("super resolution: %s", !xr_.pico_layer_settings ? "not offered by the runtime" : pico_sr_ == 2 ? "NGSR" : pico_sr_ == 1 ? "GSR" : "off");
  const bool smaller = c.output_size > c.width && c.output_size <= 8192;
  warp_ = smaller ? nlp::EdgeWarp::Make(c.warp_center, c.warp_edge, float(c.width) / float(c.output_size)) : nlp::EdgeWarp{};
  const bool compositor_sr = smaller && !warp_.on && PicoSuperResolution();
  const int out_w = smaller && !compositor_sr ? int(c.output_size) : int(c.width);
  const int out_h = smaller && !compositor_sr ? int(c.output_size) : int(c.height);
  if (out_w != swapchains_[0].width || out_h != swapchains_[0].height) CreateSwapchains(out_w, out_h);
  if (compositor_sr) LOGI("upscaling %ux%u to %u per eye: PICO compositor, %s", c.width, c.height, c.output_size, pico_sr_ == 2 ? "NGSR" : "GSR");
  else if (warp_.on)
    LOGI("edge compression: %ux%u expanded to %dx%d per eye, centre at %.0f%% density%s", c.width, c.height, out_w, out_h,
         warp_.k * 100, sr_expanded_ && PicoSuperResolution() ? ", then PICO compositor super resolution" : "");
  else if (smaller) LOGI("upscaling %ux%u to %dx%d per eye: shader", c.width, c.height, out_w, out_h);
  bool ok = decoders_[0].Start(c.codec, int(c.width), int(c.height), c.fps) &&
            decoders_[1].Start(c.codec, int(c.width), int(c.height), c.fps);
  if (xrRequestDisplayRefreshRateFB_ && c.fps > 0) xrRequestDisplayRefreshRateFB_(session_, c.fps);
  cfg_ = c;
  want_audio_ = c.audio;
  body_face_.Configure(c.tracking);
  RememberGazeWanted(c.tracking);
  video_ready_ = ok;
  if (ok) net_.Send(nlp::kKeyFrameRequest, nullptr, 0);
}

void App::OnMessage(uint8_t type, const uint8_t* data, size_t size) {
  switch (type) {
    case nlp::kStreamConfig:
      if (size >= offsetof(nlp::StreamConfig, mode) + sizeof(uint32_t)) {
        // The desktop shows in the window now: a desktop streamer that reached this activity is told to stop.
        uint32_t mode = 0;
        std::memcpy(&mode, data + offsetof(nlp::StreamConfig, mode), sizeof mode);
        if (mode == nlp::kModeDesktop) {
          LOGI("stream: a desktop stream reached the SteamVR activity, closing it");
          nlp::DesktopCommand dc{nlp::kDesktopQuit};
          net_.Send(nlp::kDesktopCommand, &dc, sizeof dc);
          break;
        }
      }
      if (size >= offsetof(nlp::StreamConfig, fov)) {   // older PCs send no field of view
        std::lock_guard<std::mutex> l(cfg_mu_);
        pending_cfg_ = nlp::StreamConfig{};
        std::memcpy(&pending_cfg_, data, std::min(size, sizeof pending_cfg_));
        cfg_pending_ = true;
      }
      break;
    case nlp::kAudioSettings:
      if (size >= sizeof(nlp::AudioSettings)) {
        nlp::AudioSettings a;
        std::memcpy(&a, data, sizeof a);
        pc_audio_volume_ = int(std::min<uint32_t>(a.volume, 100));
        pc_audio_mic_ = a.mic != 0;
        pc_audio_pending_ = true;
        LOGI("audio settings from the PC: volume %u%%, microphone %s", a.volume, a.mic ? "on" : "muted");
      }
      break;
    case nlp::kTrackingRequest:
      if (size >= sizeof(uint32_t)) {
        uint32_t f = 0;
        std::memcpy(&f, data, sizeof f);
        tracking_request_ = int64_t(f);
      }
      break;
    case nlp::kVideo: {
      if (size < sizeof(nlp::VideoHeader) || !video_ready_) break;
      nlp::VideoHeader h;
      std::memcpy(&h, data, sizeof h);
      if (h.eye > 1) break;
      frames_received_++;
      std::lock_guard<std::mutex> l(dec_mu_);
      if (video_ready_ && !decoders_[h.eye].Submit(h, data + sizeof h, size - sizeof h)) {
        // Dropped (decoder busy): the next frames refer to it, so ask for a key frame, at most every 200 ms.
        int64_t now = NowNs();
        if (now - last_key_request_ns_ > 200000000) {
          last_key_request_ns_ = now;
          key_asked_++;
          net_.Send(nlp::kKeyFrameRequest, nullptr, 0);
        }
      }
      break;
    }
    case nlp::kDesktopInfo:
      if (size >= sizeof(nlp::DesktopInfo)) {
        std::lock_guard<std::mutex> l(desktop_mu_);
        std::memcpy(&desktop_info_, data, sizeof desktop_info_);
        desktop_info_.name[sizeof desktop_info_.name - 1] = 0;
      }
      break;
    case nlp::kAudio:
      if (size >= sizeof(nlp::AudioHeader)) {
        nlp::AudioHeader h;
        std::memcpy(&h, data, sizeof h);
        size_t frames = (size - sizeof h) / 4;
        if (h.channels == 2 && frames) audio_out_.Push(reinterpret_cast<const int16_t*>(data + sizeof h), frames);
      }
      break;
    case nlp::kHaptics:
      if (size >= sizeof(nlp::Haptics)) {
        nlp::Haptics hp;
        std::memcpy(&hp, data, sizeof hp);
        std::lock_guard<std::mutex> l(haptic_mu_);
        haptics_.push_back(hp);
      }
      break;
    case nlp::kPing:
      if (size >= sizeof(nlp::Ping)) {
        nlp::Pong p{};
        std::memcpy(&p.pc_time_ns, data, 8);  // headset_time stays 0 in this prototype
        net_.Send(nlp::kPong, &p, sizeof p);
      }
      break;
    default:
      break;
  }
}

void App::SendInfoIfChanged(const XrView* views, const XrFrameState& fs) {
  nlp::HeadsetInfo info{};
  info.magic = nlp::kMagic;
  info.version = nlp::kVersion;
  info.recommended_width = rec_width_;
  info.recommended_height = rec_height_;
  if (fs.predictedDisplayPeriod > 0) refresh_hz_ = std::round(1e9f / float(fs.predictedDisplayPeriod));
  info.refresh_hz = refresh_hz_;
  for (int e = 0; e < 2; e++) {
    info.fov[e][0] = views[e].fov.angleLeft;
    info.fov[e][1] = views[e].fov.angleRight;
    info.fov[e][2] = views[e].fov.angleUp;
    info.fov[e][3] = views[e].fov.angleDown;
    info.eye_offset[e][0] = views[e].pose.position.x;
    info.eye_offset[e][1] = views[e].pose.position.y;
    info.eye_offset[e][2] = views[e].pose.position.z;
  }
  info.codecs = kDecoderCodecs;
  // When the runtime sharpens the video (PICO's super resolution, Meta's compositor filter), our shader stays light:
  // the PC sharpens instead.
  // The menu's sharpness then sets the PC's strength (its "Auto": full strength).
  if (RuntimeSharpens()) {
    info.flags |= nlp::kInfoSharpenOnPc;
    if (menu_settings_.sharpen >= 0)
      info.flags |= uint16_t(uint16_t(std::min(100, menu_settings_.sharpen) + 1) << nlp::kInfoSharpenShift);
  }
  std::strncpy(info.name, device_name_.c_str(), sizeof info.name - 1);
  bool changed = !info_sent_ || resend_info_.exchange(false) || info.refresh_hz != sent_info_.refresh_hz ||
                 info.flags != sent_info_.flags;
  for (int e = 0; e < 2 && !changed; e++)
    for (int k = 0; k < 4; k++)
      if (std::fabs(info.fov[e][k] - sent_info_.fov[e][k]) > 0.002f) changed = true;
  for (int e = 0; e < 2 && !changed; e++)
    for (int k = 0; k < 3; k++)
      if (std::fabs(info.eye_offset[e][k] - sent_info_.eye_offset[e][k]) > 0.0005f) changed = true;
  if (changed && net_.Send(nlp::kHeadsetInfo, &info, sizeof info)) {
    if (!info_sent_) SendAudioSettings(false);   // tells the PC this app shares the volume and microphone
    sent_info_ = info;
    info_sent_ = true;
    LOGI("headset info: %.0f Hz, fov L %.3f %.3f %.3f %.3f, IPD %.4f", info.refresh_hz, info.fov[0][0], info.fov[0][1],
         info.fov[0][2], info.fov[0][3], std::fabs(info.eye_offset[1][0] - info.eye_offset[0][0]));
    for (int e = 0; e < 2; e++)
      LOGI("eye %d: offset %.4f %.4f %.4f, rotation %.4f %.4f %.4f %.4f", e, views[e].pose.position.x,
           views[e].pose.position.y, views[e].pose.position.z, views[e].pose.orientation.x, views[e].pose.orientation.y,
           views[e].pose.orientation.z, views[e].pose.orientation.w);
  }
}

// Called once per display frame, after the pictures are updated: when a new picture is shown, its pose was sampled
// for pose_time = (display time then + horizon then); it is on screen at this display time, so the full pipeline
// latency is (display time - pose_time + horizon). The horizon follows it, smoothed.
void App::UpdatePrediction(const XrFrameState& fs) {
  const FramePose& p = video_[0].pose;
  if (!video_[0].image || p.frame == last_shown_frame_ || p.pose_time <= 0) return;
  last_shown_frame_ = p.frame;
  {
    XrSpaceLocation now{XR_TYPE_SPACE_LOCATION};
    if (XR_SUCCEEDED(xrLocateSpace(view_space_, base_space_, fs.predictedDisplayTime, &now))) {
      XrPosef r = GetPose(p.pose);
      float dx = r.position.x - now.pose.position.x, dy = r.position.y - now.pose.position.y,
            dz = r.position.z - now.pose.position.z;
      miss_mm_ = std::max(miss_mm_, std::sqrt(dx * dx + dy * dy + dz * dz) * 1000.0f);
      const XrQuaternionf &a = r.orientation, &b = now.pose.orientation;
      float d = std::fabs(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w);
      miss_deg_ = std::max(miss_deg_, 2.0f * std::acos(std::min(1.0f, d)) * 57.29578f);
    }
  }
  int64_t lat = int64_t(fs.predictedDisplayTime) - p.pose_time + horizon_ns_;
  if (lat < 0 || lat > 200000000) return;   // stale or from an earlier session
  latency_ns_ = latency_ns_ ? latency_ns_ + (lat - latency_ns_) / 20 : lat;
  horizon_ns_ = std::min<int64_t>(100000000, latency_ns_ * int64_t(predict_pct_) / 100);
}

nlp::Tracking App::ReadTracking(XrTime target, XrTime display, const XrSpaceLocation& head,
                                 const XrSpaceVelocity& head_vel) {
  nlp::Tracking t{};
  t.time = target;
  const XrSpaceLocationFlags pose_ok = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
  if ((head.locationFlags & pose_ok) == pose_ok) t.head_flags |= 1;
  // Tracking statistics: frames where the runtime only estimates the head (not tracked), and the largest change of
  // head position between two frames.
  if (!(head.locationFlags & XR_SPACE_LOCATION_POSITION_TRACKED_BIT)) head_untracked_++;
  if (!(head.locationFlags & XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT)) head_rot_untracked_++;
  {
    const XrVector3f& p = head.pose.position;
    if (have_last_head_) {
      float dx = p.x - last_head_.x, dy = p.y - last_head_.y, dz = p.z - last_head_.z;
      float d = std::sqrt(dx * dx + dy * dy + dz * dz) * 1000.0f;
      if (d > head_jump_mm_) head_jump_mm_ = d;
    }
    if (have_last_head_) {
      const XrQuaternionf &a = head.pose.orientation, &b = last_head_q_;
      float d = std::fabs(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w);
      head_turn_deg_ = std::max(head_turn_deg_, 2.0f * std::acos(std::min(1.0f, d)) * 57.29578f);
    }
    last_head_q_ = head.pose.orientation;
    last_head_ = p;
    have_last_head_ = true;
  }
  PutPose(t.head, head.pose);
  if (head_vel.velocityFlags & XR_SPACE_VELOCITY_LINEAR_VALID_BIT) {
    t.head_flags |= 2;
    std::memcpy(t.head_linear_velocity, &head_vel.linearVelocity, 12);
    std::memcpy(t.head_angular_velocity, &head_vel.angularVelocity, 12);
  }
  if (state_ == XR_SESSION_STATE_FOCUSED && action_set_) {
    XrActiveActionSet aas[2] = {{action_set_, XR_NULL_PATH}, {gaze_set_, XR_NULL_PATH}};
    XrActionsSyncInfo si{XR_TYPE_ACTIONS_SYNC_INFO};
    si.countActiveActionSets = gaze_set_ ? 2 : 1;
    si.activeActionSets = aas;
    xrSyncActions(session_, &si);
    for (int h = 0; h < 2; h++) {
      nlp::ControllerState& c = t.hand[h];
      XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
      gi.subactionPath = hand_path_[h];
      auto f = [&](XrAction a) {
        XrActionStateFloat s{XR_TYPE_ACTION_STATE_FLOAT};
        gi.action = a;
        xrGetActionStateFloat(session_, &gi, &s);
        return s.isActive ? s.currentState : 0.0f;
      };
      auto b = [&](XrAction a) {
        XrActionStateBoolean s{XR_TYPE_ACTION_STATE_BOOLEAN};
        gi.action = a;
        xrGetActionStateBoolean(session_, &gi, &s);
        return s.isActive && s.currentState;
      };
      XrActionStatePose ps{XR_TYPE_ACTION_STATE_POSE};
      gi.action = a_grip_pose_;
      xrGetActionStatePose(session_, &gi, &ps);
      if (ps.isActive) c.flags |= 1;
      c.trigger = f(a_trigger_);
      c.grip = f(a_squeeze_);
      XrActionStateVector2f vs{XR_TYPE_ACTION_STATE_VECTOR2F};
      gi.action = a_stick_;
      xrGetActionStateVector2f(session_, &gi, &vs);
      if (vs.isActive) { c.stick_x = vs.currentState.x; c.stick_y = vs.currentState.y; }
      if (b(a_btn_a_)) c.buttons |= nlp::kBtnA;
      if (b(a_btn_b_)) c.buttons |= nlp::kBtnB;
      if (b(a_menu_)) c.buttons |= nlp::kBtnMenu;
      if (b(a_stick_click_)) c.buttons |= nlp::kBtnStickClick;
      if (b(a_stick_touch_)) c.buttons |= nlp::kBtnStickTouch;
      if (b(a_trigger_touch_)) c.buttons |= nlp::kBtnTriggerTouch;
      if (c.trigger > 0.75f) c.buttons |= nlp::kBtnTriggerClick;
      if (c.grip > 0.75f) c.buttons |= nlp::kBtnGripClick;
      XrSpaceVelocity v{XR_TYPE_SPACE_VELOCITY};
      XrSpaceLocation l{XR_TYPE_SPACE_LOCATION, &v};
      if (XR_SUCCEEDED(xrLocateSpace(grip_space_[h], base_space_, display, &l)) &&
          (l.locationFlags & pose_ok) == pose_ok) {
        c.flags |= 2;
        PutPose(c.pose, l.pose);
        if (v.velocityFlags & XR_SPACE_VELOCITY_LINEAR_VALID_BIT) {
          c.flags |= 4;
          std::memcpy(c.linear_velocity, &v.linearVelocity, 12);
          std::memcpy(c.angular_velocity, &v.angularVelocity, 12);
        }
      }
      XrSpaceLocation la{XR_TYPE_SPACE_LOCATION};
      if (XR_SUCCEEDED(xrLocateSpace(aim_space_[h], base_space_, display, &la))) PutPose(c.aim, la.pose);
    }
    std::vector<nlp::Haptics> hs;
    {
      std::lock_guard<std::mutex> l(haptic_mu_);
      hs.swap(haptics_);
    }
    for (auto& hp : hs) {
      if (hp.hand > 1) continue;
      XrHapticVibration vib{XR_TYPE_HAPTIC_VIBRATION};
      vib.amplitude = hp.amplitude;
      vib.duration = hp.duration_s > 0 ? XrDuration(hp.duration_s * 1e9) : XR_MIN_HAPTIC_DURATION;
      vib.frequency = hp.frequency > 0 ? hp.frequency : XR_FREQUENCY_UNSPECIFIED;
      XrHapticActionInfo hi{XR_TYPE_HAPTIC_ACTION_INFO};
      hi.action = a_haptic_;
      hi.subactionPath = hand_path_[hp.hand];
      xrApplyHapticFeedback(session_, &hi, reinterpret_cast<XrHapticBaseHeader*>(&vib));
    }
  }
  return t;
}

// Puts the panel 2 m in front of the head, facing it, a little below eye level.
void App::PlacePanel(const XrPosef& head) {
  XrVector3f f = Rotate(head.orientation, {0, 0, -1});
  float n = std::sqrt(f.x * f.x + f.z * f.z);
  if (n < 0.1f) { f = {0, 0, -1}; n = 1; }   // looking straight up or down: face -z
  f = {f.x / n, 0, f.z / n};
  float yaw = std::atan2(-f.x, -f.z);
  panel_pose_.orientation = {0, std::sin(yaw / 2), 0, std::cos(yaw / 2)};
  panel_pose_.position = {head.position.x + 2.0f * f.x, head.position.y - 0.15f, head.position.z + 2.0f * f.z};
}

// Shows the panel when no picture comes from the PC, or as a menu over the game (long press on the left menu
// button), moves the ray, handles clicks, and keeps the controllers' input away from the game while the menu is
// open. Returns whether the panel is shown.
bool App::UpdatePanel(nlp::Tracking& t, const XrSpaceLocation& head, bool streaming) {
  int64_t now = NowNs();
  // Left menu button: a long press opens the menu, a short one goes to the game (or closes the menu).
  nlp::ControllerState& left = t.hand[0];
  bool menu = left.buttons & nlp::kBtnMenu;
  left.buttons &= ~uint32_t(nlp::kBtnMenu);
  if (menu && !menu_was_) { menu_down_ns_ = now; menu_consumed_ = false; }
  if (menu && !menu_consumed_ && now - menu_down_ns_ > 600000000) {
    menu_consumed_ = true;
    if (streaming && !menu_open_) menu_open_ = true;
  }
  if (!menu && menu_was_ && !menu_consumed_) {
    if (menu_open_) menu_open_ = false;
    else if (streaming) menu_forward_until_ns_ = now + 100000000;   // replay the short press for the game
  }
  menu_was_ = menu;
  // Test hook: `setprop debug.newlink.menu <n>` opens the menu once per new n (as the long press does).
  {
    static int64_t last_menu_check_ns = 0;
    static char last_menu[PROP_VALUE_MAX] = "";
    static bool menu_primed = false;   // a value left from an earlier run does not open it
    if (now - last_menu_check_ns > 200000000) {
      last_menu_check_ns = now;
      char p[PROP_VALUE_MAX] = "";
      if (__system_property_get("debug.newlink.menu", p) > 0 && std::strcmp(p, last_menu) != 0) {
        std::strcpy(last_menu, p);
        if (menu_primed && streaming) menu_open_ = true;
      }
      menu_primed = true;
    }
  }
  if (!streaming) menu_open_ = false;
  if (!menu_open_ && now < menu_forward_until_ns_) left.buttons |= nlp::kBtnMenu;

  bool shown = panel_ok_ && (!streaming || menu_open_);
  if (shown && !panel_shown_) PlacePanel(head.pose);
  panel_shown_ = shown;
  ray_hit_ = false;
  if (!shown) return false;

  // Ray of the hand that last pressed its trigger.
  bool click = UpdateTriggers(t);
  float u = -1, v = -1;
  // Test hook: `setprop debug.newlink.click <n>:<x>:<y>` clicks at panel pixel (x, y) once per new n.
  static char last_click[PROP_VALUE_MAX] = "";
  static int64_t last_click_check_ns = 0;
  float test_u = -1, test_v = -1;
  if (now - last_click_check_ns > 200000000) {
    last_click_check_ns = now;
    char p[PROP_VALUE_MAX] = "";
    int n = 0, x = 0, y = 0;
    static bool primed = false;   // a value left from an earlier run does not click
    if (__system_property_get("debug.newlink.click", p) > 0 && std::strcmp(p, last_click) != 0) {
      std::strcpy(last_click, p);
      if (primed && std::sscanf(p, "%d:%d:%d", &n, &x, &y) == 3) {
        test_u = float(x) / Panel::kWidth;
        test_v = float(y) / Panel::kHeight;
        LOGI("test click at %d,%d", x, y);
      }
    }
    primed = true;
  }
  const nlp::ControllerState& c = t.hand[ray_hand_];
  if (c.flags & 2) {
    float dist = 1.5f;
    if (!RayHit(c, panel_pose_, Panel::kMetersWide, Panel::kMetersHigh, &u, &v, &dist)) dist = 1.5f;
    SetRay(c, dist);
  }

  PanelModel m;
  m.ctl = control_.Get();
  // The PC answered the desktop request: its streamer connects to the stream, which opens now (not before, or a
  // running SteamVR could take it first).
  if (desktop_asked_ && m.ctl.launch_target == nlc::kDesktop && m.ctl.launch_result >= 0) {
    desktop_asked_ = false;
    if (m.ctl.launch_result == nlc::kStarted || m.ctl.launch_result == nlc::kAlreadyRunning) StartStream();
  }
  m.stream_on = stream_on_;
  m.vr_activity = true;
  m.desktop = Desktop() && streaming;
  {
    std::lock_guard<std::mutex> l(desktop_mu_);
    m.desktop_screen = int(desktop_info_.screen);
    m.desktop_screens = int(desktop_info_.screen_count);
  }
  m.streaming = streaming;
  m.menu_open = menu_open_;
  m.eye_width = int(cfg_.width);
  m.fps = refresh_hz_;
  m.mbps = stat_mbps_;
  m.decode_ms = stat_decode_ms_;
  m.sharpen = menu_settings_.sharpen;
  // Under PICO's super resolution "Auto" is full strength (see where sharpen_ is chosen); the menu stays usable.
  m.pc_sharpen = sharpen_by_runtime_ ? 100 : int(pc_sharpen_);   // under PICO's super resolution: the PC's default
  m.sharpen_by_runtime = false;
  m.color = menu_settings_.color;
  m.pc_color = int(cfg_.color_mode <= 2 ? cfg_.color_mode : 0);
  m.volume = menu_settings_.volume;
  m.mic = menu_settings_.mic;
  m.mic_used = (audio_state_ & nlp::kMicToPc) != 0;
  m.dimming_available = xr_.local_dimming;
  m.dimming = menu_settings_.dimming;
  if (test_u >= 0) {   // hover first so the click lands on the button under that point
    panel_.Update(m, test_u, test_v, false);
    u = test_u;
    v = test_v;
    click = true;
  }
  PanelAction a = panel_.Update(m, u, v, click);
  switch (a.kind) {
    case PanelAction::kChoose: control_.Choose(a.pc); break;
    case PanelAction::kShowList: control_.ShowList(); break;
    case PanelAction::kLaunchSteamVr:
      // Starts SteamVR if it is not open yet; either way its picture is now welcome.
      if (!(m.ctl.flags & nlc::kSteamVrRunning)) control_.Launch(nlc::kSteamVr);
      StartStream();
      break;
    case PanelAction::kLaunchDesktop: control_.Launch(nlc::kDesktop); desktop_asked_ = true; break;
    case PanelAction::kResume: menu_open_ = false; break;
    case PanelAction::kNextScreen: {
      nlp::DesktopCommand dc{nlp::kDesktopNextScreen};
      net_.Send(nlp::kDesktopCommand, &dc, sizeof dc);
      menu_open_ = false;
      break;
    }
    case PanelAction::kRecenter: recenter_desktop_ = true; menu_open_ = false; break;
    case PanelAction::kSharpen: menu_settings_.sharpen = a.value; SaveMenuSettings(); break;
    case PanelAction::kColor: menu_settings_.color = a.value; SaveMenuSettings(); break;
    case PanelAction::kVolume: menu_settings_.volume = a.value; SaveMenuSettings(); SendAudioSettings(true); break;
    case PanelAction::kMic: menu_settings_.mic = a.value != 0; SaveMenuSettings(); SendAudioSettings(true); break;
    case PanelAction::kDimming: menu_settings_.dimming = a.value != 0; SaveMenuSettings(); break;
    case PanelAction::kBackHome: ANativeActivity_finish(app_->activity); break;
    case PanelAction::kQuitDesktop: {
      nlp::DesktopCommand dc{nlp::kDesktopQuit};
      net_.Send(nlp::kDesktopCommand, &dc, sizeof dc);
      menu_open_ = false;
      StopStream();
      break;
    }
    default: break;
  }
  if (streaming) {   // the menu is open: the game gets no input meanwhile
    for (auto& h : t.hand) { h.buttons = 0; h.trigger = h.grip = h.stick_x = h.stick_y = 0; }
  }
  return true;
}

bool App::UpdateTriggers(const nlp::Tracking& t) {
  bool click = false;
  for (int h = 0; h < 2; h++) {
    float tr = t.hand[h].trigger;
    bool down = trigger_down_[h] ? tr > 0.55f : tr > 0.75f;
    if (down && !trigger_down_[h]) {
      if (h == ray_hand_) click = true;
      else left_held_back_ = true;   // this press only moves the ray to that hand
      ray_hand_ = h;
    }
    trigger_down_[h] = down;
  }
  if (!trigger_down_[ray_hand_]) left_held_back_ = false;
  return click;
}

bool App::RayHit(const nlp::ControllerState& c, const XrPosef& quad, float w, float h, float* u, float* v, float* dist) {
  if (!(c.flags & 2)) return false;
  XrPosef aim = GetPose(c.aim);
  XrVector3f d = Rotate(aim.orientation, {0, 0, -1});
  XrQuaternionf inv{-quad.orientation.x, -quad.orientation.y, -quad.orientation.z, quad.orientation.w};
  XrVector3f o = Rotate(inv, {aim.position.x - quad.position.x, aim.position.y - quad.position.y,
                              aim.position.z - quad.position.z});
  XrVector3f ld = Rotate(inv, d);
  if (!(ld.z < -1e-4f && o.z > 0)) return false;
  float k = -o.z / ld.z;
  float pu = (o.x + k * ld.x) / w + 0.5f, pv = 0.5f - (o.y + k * ld.y) / h;
  if (pu < 0 || pu > 1 || pv < 0 || pv > 1) return false;
  *u = pu;
  *v = pv;
  *dist = k;
  return true;
}

void App::SetRay(const nlp::ControllerState& c, float dist) {
  XrPosef aim = GetPose(c.aim);
  XrVector3f d = Rotate(aim.orientation, {0, 0, -1});
  ray_hit_ = true;
  ray_from_ = aim.position;
  ray_to_ = {aim.position.x + d.x * dist, aim.position.y + d.y * dist, aim.position.z + d.z * dist};
}

// The virtual screen: in front of the user at eye height, facing them, upright.
void App::PlaceDesktop(const XrPosef& head) {
  XrVector3f f = Rotate(head.orientation, {0, 0, -1});
  float n = std::sqrt(f.x * f.x + f.z * f.z);
  if (n < 0.1f) { f = {0, 0, -1}; n = 1; }
  f = {f.x / n, 0, f.z / n};
  float yaw = std::atan2(-f.x, -f.z);
  desktop_pose_.orientation = {0, std::sin(yaw / 2), 0, std::cos(yaw / 2)};
  desktop_pose_.position = {head.position.x + 2.0f * f.x, head.position.y, head.position.z + 2.0f * f.z};
  desktop_placed_ = true;
}

// The ray of the controller that last pressed its trigger is the PC's mouse: where it meets the virtual screen, the
// trigger (left button), the grip (right button), the stick click (middle button) and the stick (wheel).
void App::UpdateDesktopPointer(const nlp::Tracking& t, float dt) {
  UpdateTriggers(t);
  const nlp::ControllerState& c = t.hand[ray_hand_];
  const float w = kDesktopMetersWide, h = cfg_.width ? w * float(cfg_.height) / float(cfg_.width) : w * 0.5625f;
  nlp::Pointer p{-1, -1, 0, 0, 0};
  float dist = 0;
  if (RayHit(c, desktop_pose_, w, h, &p.u, &p.v, &dist)) SetRay(c, dist);
  else if (c.flags & 2) SetRay(c, 2.5f);
  if (trigger_down_[ray_hand_] && !left_held_back_) p.buttons |= nlp::kPointerLeft;
  if (c.grip > 0.75f) p.buttons |= nlp::kPointerRight;
  if (c.buttons & nlp::kBtnStickClick) p.buttons |= nlp::kPointerMiddle;
  // Stick: up to about 12 notches a second, past a dead zone; the larger axis only.
  auto speed = [](float x) { float a = std::fabs(x); return a < 0.25f ? 0.0f : (x > 0 ? 1.0f : -1.0f) * (a - 0.25f) / 0.75f; };
  const bool vertical = std::fabs(c.stick_y) >= std::fabs(c.stick_x);
  wheel_acc_ += vertical ? speed(c.stick_y) * 1440.0f * dt : 0;
  hwheel_acc_ += vertical ? 0 : speed(c.stick_x) * 1440.0f * dt;
  if (!speed(c.stick_y)) wheel_acc_ = 0;
  if (!speed(c.stick_x)) hwheel_acc_ = 0;
  p.wheel = int32_t(wheel_acc_);
  p.hwheel = int32_t(hwheel_acc_);
  wheel_acc_ -= float(p.wheel);
  hwheel_acc_ -= float(p.hwheel);
  // Sent when something changed: a move of a tenth of a pixel or more on a 2560 px screen, a button, the wheel.
  const bool moved = std::fabs(p.u - pointer_sent_.u) > 0.00004f || std::fabs(p.v - pointer_sent_.v) > 0.00004f;
  if (moved || p.buttons != pointer_sent_.buttons || p.wheel || p.hwheel) {
    net_.Send(nlp::kPointer, &p, sizeof p);
    pointer_sent_ = p;
  }
}

// Copies the PC's screen into the virtual screen's swapchain (natural colours, no sharpening: text stays as is).
void App::DrawDesktop() {
  uint32_t idx = 0;
  XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
  xrAcquireSwapchainImage(desktop_sc_.handle, &ai, &idx);
  XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
  wi.timeout = XR_INFINITE_DURATION;
  xrWaitSwapchainImage(desktop_sc_.handle, &wi);
  glBindFramebuffer(GL_FRAMEBUFFER, desktop_sc_.fbos[idx]);
  glViewport(0, 0, desktop_sc_.width, desktop_sc_.height);
  glDisable(GL_BLEND);
  glUseProgram(program_);
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_EXTERNAL_OES, video_[0].texture);
  glUniform1i(glGetUniformLocation(program_, "tex"), 0);
  glUniform2f(glGetUniformLocation(program_, "texel"), 1.0f / float(desktop_sc_.width), 1.0f / float(desktop_sc_.height));
  glUniform1f(glGetUniformLocation(program_, "sharp"), 0.0f);
  glUniform4f(glGetUniformLocation(program_, "warp"), 0, 0, 0, 1);
  glUniform3f(glGetUniformLocation(program_, "fovea"), 0.5f, 0.5f, 1);
  glUniform1i(glGetUniformLocation(program_, "color_mode"), 0);
  glUniform1f(glGetUniformLocation(program_, "saturation"), 1.0f);
  glBindVertexArray(vao_);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  // The PC's own mouse pointer is not in the captured picture: a small dot shows where the ray points, a dark
  // outline around a light centre so that it shows on any background. The framebuffer's rows go bottom-up.
  const nlp::Pointer& p = pointer_sent_;
  if (p.u >= 0 && p.v >= 0) {
    const int r = std::max(4, desktop_sc_.width / 320);
    const int x = int(p.u * float(desktop_sc_.width)), y = int((1 - p.v) * float(desktop_sc_.height));
    glEnable(GL_SCISSOR_TEST);
    glScissor(x - r - 2, y - r - 2, 2 * r + 4, 2 * r + 4);
    glClearColor(0.02f, 0.02f, 0.05f, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glScissor(x - r, y - r, 2 * r, 2 * r);
    glClearColor(p.buttons ? 0.45f : 1.0f, p.buttons ? 0.55f : 1.0f, 1.0f, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);
  }
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
  xrReleaseSwapchainImage(desktop_sc_.handle, &ri);
}

void App::StartStream() {
  if (stream_on_) return;
  stream_on_ = true;
  net_.Start(device_name_, [this](uint8_t t, const uint8_t* d, size_t n) { OnMessage(t, d, n); },
             [this](bool connected) {
               if (connected) {
                 resend_info_ = true;
               } else {
                 video_ready_ = false;
                 want_audio_ = 0;  // the microphone stops at the next audio update (within a second)
               }
             });
  LOGI("stream: waiting for the PC on TCP %d", nlp::kTcpPort);
}

void App::StopStream() {
  if (!stream_on_) return;
  stream_on_ = false;
  net_.Stop();
  video_ready_ = false;
  want_audio_ = 0;
  {
    std::lock_guard<std::mutex> l(cfg_mu_);
    cfg_pending_ = false;
  }
  cfg_.mode = nlp::kModeVr;
  body_face_.Configure(0);
  LOGI("stream: closed, back to the home screen");
}

void App::StopAudio() {
  std::lock_guard<std::mutex> l(audio_mu_);
  if (audio_state_ & nlp::kAudioToHeadset) audio_out_.Stop();
  if (audio_state_ & nlp::kMicToPc) mic_.Stop();
  audio_state_ = 0;
}

// Starts or stops the PC sound and the microphone as the PC asks (render thread, once per second). The
// microphone only runs while a PC is connected and asks for it.
void App::UpdateAudio() {
  wifi_lock_.Hold(env_, app_->activity->clazz, net_.connected());
  uint32_t want = net_.connected() ? want_audio_.load() : 0;
  std::lock_guard<std::mutex> l(audio_mu_);
  if ((want & nlp::kAudioToHeadset) && !(audio_state_ & nlp::kAudioToHeadset)) {
    if (audio_out_.Start()) {
      audio_state_ |= nlp::kAudioToHeadset;
      audio_out_.dropped_frames = 0;   // what arrived while it was off is not a loss
    }
  } else if (!(want & nlp::kAudioToHeadset) && (audio_state_ & nlp::kAudioToHeadset)) {
    audio_out_.Stop();
    audio_state_ &= ~uint32_t(nlp::kAudioToHeadset);
  }
  constexpr uint32_t kMicMode = nlp::kMicNoNoiseSuppression;
  if ((audio_state_ & nlp::kMicToPc) && (want & nlp::kMicToPc) && ((want ^ audio_state_) & kMicMode)) {
    mic_.Stop();  // the PC changed the microphone processing: reopen
    audio_state_ &= ~uint32_t(nlp::kMicToPc);
  }
  if ((want & nlp::kMicToPc) && !(audio_state_ & nlp::kMicToPc)) {
    if (!HasMicPermission(env_, app_->activity->clazz)) {
      if (!mic_permission_asked_) {
        LOGI("microphone permission not granted");  // asked at start (Init); the PC sees no microphone
        mic_permission_asked_ = true;
      }
    } else if (mic_.Start([this](const int16_t* pcm, size_t frames) {
                 std::vector<uint8_t> m(sizeof(nlp::AudioHeader) + frames * 2);
                 nlp::AudioHeader h{mic_seq_++, 1, uint16_t(frames)};
                 std::memcpy(m.data(), &h, sizeof h);
                 // Muted in the menu: silence keeps the PC's playback steady instead of a gap.
                 if (!mic_muted_) std::memcpy(m.data() + sizeof h, pcm, frames * 2);
                 net_.Send(nlp::kMicrophone, m.data(), m.size());
               }, !(want & kMicMode))) {
      audio_state_ = (audio_state_ & ~kMicMode) | nlp::kMicToPc | (want & kMicMode);
    }
  } else if (!(want & nlp::kMicToPc) && (audio_state_ & nlp::kMicToPc)) {
    mic_.Stop();
    audio_state_ &= ~uint32_t(nlp::kMicToPc);
    LOGI("microphone stopped");
  }
}

void App::SendStats() {
  int64_t now = NowNs();
  if (now - last_stats_ns_ < 1000000000) return;
  double secs = last_stats_ns_ ? double(now - last_stats_ns_) / 1e9 : 1.0;
  last_stats_ns_ = now;
  uint32_t dec = decoders_[0].decoded + decoders_[1].decoded;
  uint64_t dns = decoders_[0].decode_ns_sum + decoders_[1].decode_ns_sum;
  uint64_t bytes = net_.bytes_received;
  nlp::Stats s{};
  s.frames_received = frames_received_.exchange(0);
  s.frames_decoded = dec - last_decoded_;
  s.frames_shown = frames_shown_;
  uint32_t dec_left = decoders_[0].decoded;
  uint32_t left = dec_left - last_decoded_left_;
  last_decoded_left_ = dec_left;
  s.frames_replaced = left > frames_shown_ ? left - frames_shown_ : 0;
  s.slack_min_ms = slack_n_ ? float(slack_min_) : 0;
  s.slack_avg_ms = slack_n_ ? float(slack_sum_ / slack_n_) : 0;
  if (!slacks_.empty()) {
    std::sort(slacks_.begin(), slacks_.end());
    s.slack_p05_ms = slacks_[slacks_.size() * 5 / 100];
    s.slack_p95_ms = slacks_[slacks_.size() * 95 / 100];
  }
  slacks_.clear();
  slack_sum_ = 0;
  slack_min_ = 1e9;
  slack_n_ = 0;
  s.decode_ms = s.frames_decoded ? float(double(dns - last_decode_ns_) / 1e6 / s.frames_decoded) : 0;
  s.network_kbps = float(double(bytes - last_bytes_) * 8 / 1000 / secs);
  last_decoded_ = dec;
  last_decode_ns_ = dns;
  last_bytes_ = bytes;
  frames_shown_ = 0;
  stat_mbps_ = s.network_kbps / 1000;
  if (s.frames_decoded) stat_decode_ms_ = s.decode_ms;
  {
    // To the PC app (control channel), whether or not the stream runs: NewLink and the VR Performance Logger use it.
    DeviceState d = device_.Get();
    nlc::Telemetry t{};
    t.version = 1;
    t.battery_pct = int8_t(d.battery_pct);
    t.charging = int8_t(d.charging);
    t.battery_temp_dc = int16_t(d.battery_temp_dc);
    t.thermal_status = int8_t(d.thermal_status);
    t.streaming = s.frames_received > 0 ? 1 : 0;
    t.wifi_mhz = uint32_t(d.wifi_mhz);
    t.wifi_rssi_dbm = d.wifi_rssi_dbm;
    t.wifi_tx_mbps = uint32_t(d.wifi_tx_mbps);
    t.wifi_rx_mbps = uint32_t(d.wifi_rx_mbps);
    t.display_hz = display_hz_;
    t.fps_shown = float(s.frames_shown / secs);
    t.decode_ms = s.decode_ms;
    t.network_mbps = s.network_kbps / 1000;
    t.slack_p05_ms = s.slack_p05_ms;
    t.frames_received = s.frames_received;
    t.frames_replaced = s.frames_replaced;
    control_.SendTelemetry(t, true);
  }
  if (net_.connected()) {
    net_.Send(nlp::kStats, &s, sizeof s);
    if (s.frames_received)
      LOGI("stats: received %u, decoded %u, shown %u, replaced %u, decode %.2f ms, slack min %.2f p05 %.2f avg %.2f "
           "p95 %.2f ms, %.1f Mb/s", s.frames_received, s.frames_decoded, s.frames_shown, s.frames_replaced, s.decode_ms,
           s.slack_min_ms, s.slack_p05_ms, s.slack_avg_ms, s.slack_p95_ms, s.network_kbps / 1000);
    if (s.frames_received)
      LOGI("pacing: %u display frames without a new picture, %u skipped, %u decoded < 4 ms after the previous, %u > 18 ms, "
           "jitter buffer %u; dropped at input %u+%u, longest input wait %.1f ms, pose missing %u, largest frame %u kB, "
           "key frames asked %u, waits for the other eye %u", empty_, decoders_[0].skipped.exchange(0), decoders_[0].bunched.exchange(0),
           decoders_[0].gaps.exchange(0), keep_frames_, decoders_[0].dropped.exchange(0), decoders_[1].dropped.exchange(0),
           std::max(decoders_[0].wait_ns_max.exchange(0), decoders_[1].wait_ns_max.exchange(0)) / 1e6,
           decoders_[0].pose_missing.exchange(0) + decoders_[1].pose_missing.exchange(0),
           std::max(decoders_[0].max_au.exchange(0), decoders_[1].max_au.exchange(0)) / 1000, key_asked_.exchange(0),
           eye_wait_);
    LOGI("tracking: %u frames position not tracked, %u orientation not tracked, largest head move between frames %.1f mm, "
         "%.2f deg, latency %.1f ms, predicted %.1f ms ahead, picture vs head when shown up to %.1f mm %.2f deg",
         head_untracked_, head_rot_untracked_, head_jump_mm_, head_turn_deg_, latency_ns_ / 1e6, horizon_ns_ / 1e6,
         miss_mm_, miss_deg_);
    miss_mm_ = miss_deg_ = head_turn_deg_ = 0;
    head_untracked_ = head_rot_untracked_ = 0;
    head_jump_mm_ = 0;
    empty_ = 0;
    eye_wait_ = 0;
    if (audio_state_ & nlp::kAudioToHeadset)
      LOGI("audio: buffered %d ms, underruns %u, dropped %u frames, peak %d of 32767%s, microphone %s",
           audio_out_.buffered_ms(), audio_out_.underruns.exchange(0), audio_out_.dropped_frames.exchange(0),
           audio_out_.peak.load(), audio_out_.peak.exchange(0) == 0 ? " (silence from the PC)" : "",
           mic_.running() ? "on" : "off");
  }
}

void App::PollXrEvents() {
  XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
  while (xrPollEvent(instance_, &ev) == XR_SUCCESS) {
    if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
      auto* sc = reinterpret_cast<XrEventDataSessionStateChanged*>(&ev);
      state_ = sc->state;
      LOGI("session state %d", int(state_));
      if (state_ == XR_SESSION_STATE_READY) {
        XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
        bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        session_running_ = XrOk(xrBeginSession(session_, &bi), "xrBeginSession");
        // Back in VR (the app was left for the PICO home, then picked again): the PC's picture and sound are welcome.
        if (session_running_ && stream_paused_) {
          stream_paused_ = false;
          StartStream();
        }
        // CPU and GPU at their sustained high level: the runtime otherwise lowers the clocks for a light app like
        // this one, and the network and decoder threads fall behind when the tracking services need more.
        PFN_xrPerfSettingsSetPerformanceLevelEXT set_level = nullptr;
        if (xr_.perf_settings &&
            XR_SUCCEEDED(xrGetInstanceProcAddr(instance_, "xrPerfSettingsSetPerformanceLevelEXT",
                                               reinterpret_cast<PFN_xrVoidFunction*>(&set_level))) && set_level) {
          XrResult c = set_level(session_, XR_PERF_SETTINGS_DOMAIN_CPU_EXT, XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT);
          XrResult g = set_level(session_, XR_PERF_SETTINGS_DOMAIN_GPU_EXT, XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT);
          LOGI("performance level sustained high: cpu %d, gpu %d", int(c), int(g));
        }
      } else if (state_ == XR_SESSION_STATE_STOPPING) {
        xrEndSession(session_);
        session_running_ = false;
        // Left for the PICO home (the app keeps running behind it): the stream closes, so the PC's sound stops
        // too, until the session runs again.
        if (stream_on_) {
          StopStream();
          StopAudio();
          stream_paused_ = true;
        }
      } else if (state_ == XR_SESSION_STATE_EXITING || state_ == XR_SESSION_STATE_LOSS_PENDING) {
        quit_ = true;
      }
    } else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
      quit_ = true;
    }
    ev = {XR_TYPE_EVENT_DATA_BUFFER};
  }
}

void App::Frame() {
  ApplyPendingConfig();
  if (pc_audio_pending_.exchange(false)) {
    menu_settings_.volume = std::clamp(pc_audio_volume_.load(), 0, 100);
    menu_settings_.mic = pc_audio_mic_;
    SaveMenuSettings();   // the menu shows it the next time it is drawn
  }
  XrFrameState fs{XR_TYPE_FRAME_STATE};
  if (!XR_SUCCEEDED(xrWaitFrame(session_, nullptr, &fs))) return;
  if (fs.predictedDisplayPeriod > 0) display_hz_ = 1e9f / float(fs.predictedDisplayPeriod);
  xrBeginFrame(session_, nullptr);

  XrCompositionLayerProjectionView pv[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                            {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
  XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
  XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
  // Desktop mode: the virtual screen, then the controller ray drawn over it (its own projection layer, so that the
  // screen does not hide it).
  XrCompositionLayerQuad screen{XR_TYPE_COMPOSITION_LAYER_QUAD};
  XrCompositionLayerProjectionView rv[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                            {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
  XrCompositionLayerProjection ray_layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
  const XrCompositionLayerBaseHeader* layers[4];
  uint32_t layer_count = 0;

  if (fs.shouldRender) {
    XrSpaceVelocity head_vel{XR_TYPE_SPACE_VELOCITY};
    XrSpaceLocation head{XR_TYPE_SPACE_LOCATION, &head_vel};
    xrLocateSpace(view_space_, base_space_, fs.predictedDisplayTime, &head);
    XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    XrViewState vs{XR_TYPE_VIEW_STATE};
    XrViewLocateInfo vli{XR_TYPE_VIEW_LOCATE_INFO};
    vli.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    vli.displayTime = fs.predictedDisplayTime;
    vli.space = view_space_;  // eye poses relative to the head
    uint32_t vc = 0;
    xrLocateViews(session_, &vli, &vs, 2, &vc, views);
    ReapRetired(false);
    const bool desktop = Desktop();
    if (!video_ready_) {
      for (int e = 0; e < 2; e++) ReleaseVideo(e);   // the PC is gone: no frozen picture
    } else if (desktop) {
      // One picture: the newest decoded one (the screen does not need a jitter buffer).
      uint32_t after = video_[0].image ? video_[0].pose.frame + 1 : 0;
      UpdateVideo(0, after, 0);
    } else {
      UpdateVideoPair();
    }
    bool streaming = net_.connected() && video_[0].image && (desktop || video_[1].image);
    const bool show_desktop = streaming && desktop && desktop_sc_.handle;
    if (show_desktop && (!desktop_placed_ || recenter_desktop_)) {
      PlaceDesktop(head.pose);
      recenter_desktop_ = false;
    }
    UpdatePrediction(fs);
    // The PC renders from the pose predicted for when its picture will be shown; the runtime reprojects what is
    // left of the prediction error.
    const XrTime target = fs.predictedDisplayTime + (streaming && !desktop ? horizon_ns_ : 0);
    XrSpaceVelocity pred_vel{XR_TYPE_SPACE_VELOCITY};
    XrSpaceLocation pred{XR_TYPE_SPACE_LOCATION, &pred_vel};
    if (target == fs.predictedDisplayTime || !XR_SUCCEEDED(xrLocateSpace(view_space_, base_space_, target, &pred))) {
      pred = head;
      pred_vel = head_vel;
      pred.next = &pred_vel;
    }
    nlp::Tracking t = ReadTracking(target, fs.predictedDisplayTime, pred, pred_vel);
    bool panel = UpdatePanel(t, head, streaming);
    const int64_t now_ns = NowNs();
    const float dt = last_frame_ns_ ? std::min(0.1f, float(now_ns - last_frame_ns_) / 1e9f) : 0.0f;
    last_frame_ns_ = now_ns;
    if (show_desktop && !panel) UpdateDesktopPointer(t, dt);
    if (net_.connected()) {
      SendInfoIfChanged(views, fs);
      if (!desktop) {
        const int64_t req = tracking_request_.exchange(-1);
        if (req >= 0) {
          cfg_.tracking = uint32_t(req);
          body_face_.Configure(cfg_.tracking);
          RememberGazeWanted(cfg_.tracking);
        }
        net_.Send(nlp::kTracking, &t, sizeof t);
        if (cfg_.tracking & nlp::kTrackGaze) SendGaze(target);
        nlp::Face face;
        if (body_face_.ReadFace(view_space_, target, &face)) net_.Send(nlp::kFace, &face, sizeof face);
        nlp::Body body;
        if (body_face_.ReadBody(base_space_, target, &body)) net_.Send(nlp::kBody, &body, sizeof body);
        nlp::Hands hands;
        if (body_face_.ReadHands(base_space_, target, &hands)) net_.Send(nlp::kHands, &hands, sizeof hands);
      }
    } else {
      info_sent_ = false;
      TestTracking(target);
    }
    SendStats();
    // Once per frame: about 30 frames (a third of a second at 90 Hz) to reach a new sharpening strength.
    sharp_shown_ += (sharpen_ / 100.0f - sharp_shown_) * 0.1f;

    for (int e = 0; e < 2; e++) {
      Swapchain& sc = swapchains_[e];
      uint32_t idx = 0;
      XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
      xrAcquireSwapchainImage(sc.handle, &ai, &idx);
      XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
      wi.timeout = XR_INFINITE_DURATION;
      xrWaitSwapchainImage(sc.handle, &wi);
      glBindFramebuffer(GL_FRAMEBUFFER, sc.fbos[idx]);
      glViewport(0, 0, sc.width, sc.height);
      XrPosef head_pose = head.pose;
      const bool vr_video = video_[e].image && !desktop;
      if (vr_video) head_pose = GetPose(video_[e].pose.pose);  // shown where it was rendered: the runtime reprojects
      XrPosef eye_pose = Compose(head_pose, views[e].pose);
      XrFovf layer_fov = views[e].fov;
      if (vr_video && info_sent_) {
        // The PC renders each eye from the head moved by half the IPD along x, unrotated, with the field of view
        // it reports in StreamConfig (SteamVR's actual projection, a little wider than the display): the layer must
        // say exactly that, or the picture is stretched and the two eyes do not line up.
        float half = std::fabs(sent_info_.eye_offset[1][0] - sent_info_.eye_offset[0][0]) / 2;
        XrPosef eye_local{{0, 0, 0, 1}, {e == 0 ? -half : half, 0, 0}};
        eye_pose = Compose(head_pose, eye_local);
        const float* f = cfg_.fov[e];
        if (f[1] > 0 && f[2] > 0) layer_fov = {std::atan(f[0]), std::atan(f[1]), std::atan(f[2]), std::atan(f[3])};
        else layer_fov = {sent_info_.fov[e][0], sent_info_.fov[e][1], sent_info_.fov[e][2], sent_info_.fov[e][3]};
      }
      if (vr_video) {
        const bool up = upscale_program_ && cfg_.width && sc.width > int(cfg_.width) && upscale_on_ && !warp_.on;
        const GLuint prog = up ? upscale_program_ : program_;
        glUseProgram(prog);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, video_[e].texture);
        glUniform1i(glGetUniformLocation(prog, "tex"), 0);
        glUniform2f(glGetUniformLocation(prog, "texel"), 1.0f / float(cfg_.width ? cfg_.width : sc.width),
                    1.0f / float(cfg_.height ? cfg_.height : sc.height));
        glUniform1f(glGetUniformLocation(prog, "sharp"), sharp_shown_);
        glUniform1f(glGetUniformLocation(prog, "sharp_over"), kSharpOvershoot);
        if (warp_.on) glUniform4f(glGetUniformLocation(prog, "warp"), warp_.h, warp_.k, warp_.q, 1.0f / warp_.r);
        else glUniform4f(glGetUniformLocation(prog, "warp"), 0, 0, 0, 1);
        // The centre zone aligned on whole pixels exactly as the PC did (EdgeWarp::Align).
        const int full = int(cfg_.output_size ? cfg_.output_size : sc.width);
        glUniform3f(glGetUniformLocation(prog, "fovea"), warp_.Align(video_[e].pose.fovea[0], full),
                    warp_.Align(video_[e].pose.fovea[1], full), warp_.edge);
        glUniform1f(glGetUniformLocation(prog, "tint"), fovea_tint_ / 100.0f);
        glUniform1i(glGetUniformLocation(prog, "color_mode"),
                    menu_settings_.color >= 0 ? menu_settings_.color : int(cfg_.color_mode <= 2 ? cfg_.color_mode : 0));
        glUniform1f(glGetUniformLocation(prog, "saturation"),
                    cfg_.saturation ? float(std::min(300u, cfg_.saturation)) / 100.0f : 1.4f);
        glBindVertexArray(vao_);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        if (panel) scene_.DrawVeil(0.55f);
      } else if (panel_ok_) {
        scene_.DrawRoom(eye_pose, views[e].fov);
      } else {
        glClearColor(0.005f, 0.01f, 0.04f, 1);
        glClear(GL_COLOR_BUFFER_BIT);
      }
      if (ray_hit_ && !(show_desktop && !panel)) scene_.DrawRay(eye_pose, views[e].fov, ray_from_, ray_to_);
      ray_eye_[e] = eye_pose;
      ray_fov_[e] = views[e].fov;
      glBindFramebuffer(GL_FRAMEBUFFER, 0);
      XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
      xrReleaseSwapchainImage(sc.handle, &ri);
      pv[e].pose = eye_pose;
      pv[e].fov = layer_fov;
      pv[e].subImage.swapchain = sc.handle;
      pv[e].subImage.imageRect = {{0, 0}, {sc.width, sc.height}};
    }
    // Video sharpness: the runtime's super-sampling and sharpening of the projection layer. Test switch:
    // `setprop debug.newlink.layerfx 0|1|2` (none, normal, quality), read once per second.
    static XrCompositionLayerSettingsFB fx{XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB};
    if (xr_.fb_layer_settings) {
      int64_t now = NowNs();
      if (now - layer_fx_read_ns_ > 1000000000) {
        layer_fx_read_ns_ = now;
        char p[PROP_VALUE_MAX] = "";
        uint32_t want = 2;
        if (__system_property_get("debug.newlink.layerfx", p) > 0 && p[0] >= '0' && p[0] <= '2') want = uint32_t(p[0] - '0');
        if (want != layer_fx_) LOGI("video sharpening: %u", want);
        layer_fx_ = want;
        uint32_t keep = 1;
        if (__system_property_get("debug.newlink.keep", p) > 0 && p[0] >= '0' && p[0] <= '3') keep = uint32_t(p[0] - '0');
        if (keep != keep_frames_) LOGI("video jitter buffer: %u", keep);
        keep_frames_ = keep;
        // Both eyes switch to a new picture together (default); `setprop debug.newlink.pair 0` lets each eye take
        // its own as soon as it is decoded, as before 0.1.2 (for comparisons).
        bool pair = !(__system_property_get("debug.newlink.pair", p) > 0 && p[0] == '0');
        if (pair != pair_eyes_) LOGI("eyes switch pictures together: %s", pair ? "yes" : "no");
        pair_eyes_ = pair;
        // Full strength by default, also under PICO's super resolution, which alone left the picture softer than
        // PICO Connect's. In blind captures of the same view at 2208 px (VRChat, 2026-12-03), 100 % with edges
        // overshooting by a quarter (kSharpOvershoot) kept about twice the fine detail of 50 %, with no visible
        // halo or added noise. Otherwise the menu's choice, or the PC's.
        sharpen_by_runtime_ = PicoSrOnVideo() || MetaFilterOnVideo();
        pc_sharpen_ = cfg_.sharpen ? std::min(100u, cfg_.sharpen - 1) : 100;
        // Under PICO's super resolution the menu's sharpness goes to the PC (SendInfoIfChanged): our shader stays off.
        uint32_t sh = sharpen_by_runtime_ ? 0 : menu_settings_.sharpen >= 0 ? uint32_t(menu_settings_.sharpen) : pc_sharpen_;
        if (__system_property_get("debug.newlink.sharpen", p) > 0) sh = uint32_t(std::min(100, std::max(0, std::atoi(p))));
        if (sh != sharpen_) LOGI("video sharpening (shader): %u", sh);
        sharpen_ = sh;
        uint32_t pr = 100;
        if (__system_property_get("debug.newlink.predict", p) > 0) pr = uint32_t(std::min(150, std::max(0, std::atoi(p))));
        if (pr != predict_pct_) LOGI("pose prediction: %u%% of the latency", pr);
        predict_pct_ = pr;
        // Test: `setprop debug.newlink.fovea_tint 25` tints the foveated sharp zone (percent), 0 turns it off.
        uint32_t ft = 0;
        if (__system_property_get("debug.newlink.fovea_tint", p) > 0) ft = uint32_t(std::min(100, std::max(0, std::atoi(p))));
        if (ft != fovea_tint_) LOGI("sharp zone tint: %u%%", ft);
        fovea_tint_ = ft;
        uint32_t gg = 100;
        if (__system_property_get("debug.newlink.gaze_gain", p) > 0) gg = uint32_t(std::min(300, std::max(10, std::atoi(p))));
        if (gg != gaze_gain_) LOGI("gaze reach: %u%%", gg);
        gaze_gain_ = gg;
        bool up = __system_property_get("debug.newlink.upscale", p) > 0 && p[0] == '1';
        if (up != upscale_on_) LOGI("upscaling: %s", up ? "edge-adaptive" : "bilinear");
        upscale_on_ = up;
      }
      fx.layerFlags = layer_fx_ == 2 ? XR_COMPOSITION_LAYER_SETTINGS_QUALITY_SUPER_SAMPLING_BIT_FB |
                                           XR_COMPOSITION_LAYER_SETTINGS_QUALITY_SHARPENING_BIT_FB
                    : layer_fx_ == 1 ? XR_COMPOSITION_LAYER_SETTINGS_NORMAL_SUPER_SAMPLING_BIT_FB |
                                           XR_COMPOSITION_LAYER_SETTINGS_NORMAL_SHARPENING_BIT_FB
                                     : 0;
      layer.next = (video_[0].image && !desktop && layer_fx_) ? &fx : nullptr;
    }
    // PICO's super resolution of the video (see pico_sr_ and PicoSrOnVideo). It
    // replaces the runtime's FB super-sampling, which would filter the same picture a second time.
    static nlv::XrLayerSettingsPico sr{nlv::kTypeLayerSettingsPico};
    if (video_[0].image && PicoSrOnVideo()) {
      sr.next = nullptr;
      sr.layerFlags = pico_sr_ == 2 ? nlv::kLayerSettingsNeuralSuperResolutionPico : nlv::kLayerSettingsSuperResolutionPico;
      layer.next = &sr;
    }
    layer.space = base_space_;
    layer.viewCount = 2;
    layer.views = pv;
    layers[layer_count++] = reinterpret_cast<XrCompositionLayerBaseHeader*>(&layer);
    if (show_desktop) {
      DrawDesktop();
      // Quality super-sampling: text seen from a distance shimmers less.
      static XrCompositionLayerSettingsFB sfx{XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB};
      sfx.layerFlags = XR_COMPOSITION_LAYER_SETTINGS_QUALITY_SUPER_SAMPLING_BIT_FB;
      screen.next = xr_.fb_layer_settings ? &sfx : nullptr;
      screen.space = base_space_;
      screen.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
      screen.subImage.swapchain = desktop_sc_.handle;
      screen.subImage.imageRect = {{0, 0}, {desktop_sc_.width, desktop_sc_.height}};
      screen.pose = desktop_pose_;
      screen.size = {kDesktopMetersWide, kDesktopMetersWide * float(desktop_sc_.height) / float(desktop_sc_.width)};
      layers[layer_count++] = reinterpret_cast<XrCompositionLayerBaseHeader*>(&screen);
      if (!panel && ray_hit_) {
        for (int e = 0; e < 2; e++) {
          Swapchain& sc = ray_sc_[e];
          if (sc.width != swapchains_[e].width || sc.height != swapchains_[e].height) {
            if (sc.handle) {
              for (GLuint f : sc.fbos) glDeleteFramebuffers(1, &f);
              xrDestroySwapchain(sc.handle);
              sc = Swapchain{};
            }
            MakeSwapchain(sc, swapchains_[e].width, swapchains_[e].height);
          }
          uint32_t idx = 0;
          XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
          xrAcquireSwapchainImage(sc.handle, &ai, &idx);
          XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
          wi.timeout = XR_INFINITE_DURATION;
          xrWaitSwapchainImage(sc.handle, &wi);
          glBindFramebuffer(GL_FRAMEBUFFER, sc.fbos[idx]);
          glViewport(0, 0, sc.width, sc.height);
          glClearColor(0, 0, 0, 0);
          glClear(GL_COLOR_BUFFER_BIT);
          scene_.DrawRay(ray_eye_[e], ray_fov_[e], ray_from_, ray_to_);
          glBindFramebuffer(GL_FRAMEBUFFER, 0);
          XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
          xrReleaseSwapchainImage(sc.handle, &ri);
          rv[e].pose = ray_eye_[e];
          rv[e].fov = ray_fov_[e];
          rv[e].subImage.swapchain = sc.handle;
          rv[e].subImage.imageRect = {{0, 0}, {sc.width, sc.height}};
        }
        ray_layer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        ray_layer.space = base_space_;
        ray_layer.viewCount = 2;
        ray_layer.views = rv;
        layers[layer_count++] = reinterpret_cast<XrCompositionLayerBaseHeader*>(&ray_layer);
      }
    }
    if (panel) {
      uint32_t idx = 0;
      XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
      xrAcquireSwapchainImage(panel_sc_.handle, &ai, &idx);
      XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
      wi.timeout = XR_INFINITE_DURATION;
      xrWaitSwapchainImage(panel_sc_.handle, &wi);
      glBindFramebuffer(GL_FRAMEBUFFER, panel_sc_.fbos[idx]);
      glViewport(0, 0, panel_sc_.width, panel_sc_.height);
      panel_.Draw();
      glBindFramebuffer(GL_FRAMEBUFFER, 0);
      XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
      xrReleaseSwapchainImage(panel_sc_.handle, &ri);
      quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
      quad.space = base_space_;
      quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
      quad.subImage.swapchain = panel_sc_.handle;
      quad.subImage.imageRect = {{0, 0}, {panel_sc_.width, panel_sc_.height}};
      quad.pose = panel_pose_;
      quad.size = {Panel::kMetersWide, Panel::kMetersHigh};
      layers[layer_count++] = reinterpret_cast<XrCompositionLayerBaseHeader*>(&quad);
    }
  }
  XrFrameEndInfo fe{XR_TYPE_FRAME_END_INFO};
  // Local dimming (Quest Pro): the runtime turns it on only for apps that ask, frame by frame.
  XrLocalDimmingFrameEndInfoMETA dimming{XR_TYPE_LOCAL_DIMMING_FRAME_END_INFO_META};
  dimming.localDimmingMode = menu_settings_.dimming ? XR_LOCAL_DIMMING_MODE_ON_META : XR_LOCAL_DIMMING_MODE_OFF_META;
  if (xr_.local_dimming) fe.next = &dimming;
  fe.displayTime = fs.predictedDisplayTime;
  fe.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
  fe.layerCount = layer_count;
  fe.layers = layers;
  xrEndFrame(session_, &fe);
}

bool App::Init() {
  char model[PROP_VALUE_MAX] = "";
  __system_property_get("ro.product.model", model);
  // Tests: `setprop debug.newlink.model "Quest 3"` reports another model, to try the driver's headset switch.
  char test_model[PROP_VALUE_MAX] = "";
  if (__system_property_get("debug.newlink.model", test_model) > 0) std::strcpy(model, test_model);
  device_name_ = model[0] ? model : "PICO";
  app_->activity->vm->AttachCurrentThread(&env_, nullptr);
  if (!InitXr()) return false;
  // Ask for the microphone, and PICO's face and eye data where the runtime has them, at start: the headset's
  // permission dialogs pause the app, better now than mid-game.
  if (body_face_.fb_face_available() || body_face_.fb_eyes_available())   // Meta Quest Pro
    RequestPermissions(env_, app_->activity->clazz, {kMicPermission, kMetaFacePermission, kMetaEyePermission});
  else if (body_face_.face_available())
    RequestPermissions(env_, app_->activity->clazz, {kMicPermission, kPicoFacePermission, kPicoEyePermission});
  else if (has_eye_gaze_)   // eye tracking without PICO's face data: the foveated encoding's gaze (Meta's permission)
    RequestPermissions(env_, app_->activity->clazz, {kMicPermission, kPicoEyePermission, kMetaEyePermission});
  else
    RequestPermissions(env_, app_->activity->clazz, {kMicPermission});
  panel_ok_ = scene_.Init() && panel_.Init(env_, app_->activity->clazz) && MakeSwapchain(panel_sc_, Panel::kWidth, Panel::kHeight);
  if (!panel_ok_) LOGE("panel unavailable");
  const std::string files = app_->activity->internalDataPath ? app_->activity->internalDataPath : ".";
  menu_settings_path_ = files + "/menu-settings.txt";
  menu_settings_.Load(menu_settings_path_);
  ApplyMenuSettings();
  StartSharedControl(files, device_name_);
  control_.SetCapabilities(caps_);
  SaveCapabilities(files, caps_);   // for the window, which has no OpenXR session to read them
  device_.Start(app_->activity->vm, app_->activity->clazz);
  // Started from the window's "SteamVR" choice: the stream opens at once.
  StartStream();
  LOGI("ready: %s", device_name_.c_str());
  return true;
}

void App::Run() {
  while (!app_->destroyRequested && !quit_) {
    int events;
    android_poll_source* source;
    while (ALooper_pollOnce(session_running_ ? 0 : 100, nullptr, &events, reinterpret_cast<void**>(&source)) >= 0) {
      if (source) source->process(app_, source);
      if (app_->destroyRequested) break;
    }
    PollXrEvents();
    if (session_running_) Frame();
    int64_t now = NowNs();
    if (now - last_audio_check_ns_ > 250000000) {  // also while nothing is rendered, so the microphone stops
      last_audio_check_ns_ = now;
      UpdateAudio();
    }
  }
}

void App::Shutdown() {
  StopStream();
  device_.Stop();
  net_.Stop();
  mic_.Stop();
  audio_out_.Stop();
  ReapRetired(true);
  for (int e = 0; e < 2; e++) {
    ReleaseVideo(e);
    decoders_[e].Stop();
  }
  DestroySwapchains();
  panel_.Shutdown();
  if (!panel_sc_.fbos.empty()) glDeleteFramebuffers(GLsizei(panel_sc_.fbos.size()), panel_sc_.fbos.data());
  if (panel_sc_.handle) xrDestroySwapchain(panel_sc_.handle);
  body_face_.Shutdown();
  if (session_) xrDestroySession(session_);
  if (instance_) xrDestroyInstance(instance_);
  if (display_ != EGL_NO_DISPLAY) {
    eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (context_ != EGL_NO_CONTEXT) eglDestroyContext(display_, context_);
    if (surface_ != EGL_NO_SURFACE) eglDestroySurface(display_, surface_);
    eglTerminate(display_);
  }
  wifi_lock_.Release(env_);
  if (env_) app_->activity->vm->DetachCurrentThread();
}

}  // namespace

// Two activities run this code: the floating window (android.app.NativeActivity, window_app.cpp) and the immersive
// SteamVR stream (io.github.imryuma.newlink.StreamActivity, App above).
static bool IsStreamActivity(android_app* app) {
  JNIEnv* env = nullptr;
  app->activity->vm->AttachCurrentThread(&env, nullptr);
  jclass c = env->GetObjectClass(app->activity->clazz);
  jclass cc = env->GetObjectClass(c);
  jstring name = static_cast<jstring>(env->CallObjectMethod(c, env->GetMethodID(cc, "getName", "()Ljava/lang/String;")));
  bool stream = false;
  if (name) {
    const char* s = env->GetStringUTFChars(name, nullptr);
    stream = s && std::strcmp(s, "io.github.imryuma.newlink.StreamActivity") == 0;
    env->ReleaseStringUTFChars(name, s);
    env->DeleteLocalRef(name);
  }
  env->DeleteLocalRef(cc);
  env->DeleteLocalRef(c);
  return stream;
}

void android_main(android_app* app) {
  if (!IsStreamActivity(app)) {
    RunWindowApp(app);
    return;
  }
  App a(app);
  if (a.Init()) a.Run();
  else LOGE("initialisation failed");
  a.Shutdown();
}
