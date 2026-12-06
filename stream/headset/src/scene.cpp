#include "scene.h"

#include <android/log.h>

#include <cmath>

#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "NewLink", __VA_ARGS__)

namespace {

const char* kFullVs = R"(#version 300 es
out vec2 ndc;
void main() {
  vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
  ndc = p * 2.0 - 1.0;
  gl_Position = vec4(ndc, 0.0, 1.0);
})";
// Linear colours: the swapchain is sRGB. Floor at y = 0 (stage space), grid every 0.8 m fading with distance.
const char* kRoomFs = R"(#version 300 es
precision highp float;
uniform vec4 tans;   // tangents: left, right, down, up
uniform vec4 q;      // eye orientation
uniform vec3 eye;
in vec2 ndc;
out vec4 color;
vec3 rot(vec4 q, vec3 v) { vec3 t = 2.0 * cross(q.xyz, v); return v + q.w * t + cross(q.xyz, t); }
void main() {
  vec2 s = ndc * 0.5 + 0.5;
  vec3 d = normalize(rot(q, vec3(mix(tans.x, tans.y, s.x), mix(tans.z, tans.w, s.y), -1.0)));
  vec3 sky = mix(vec3(0.006, 0.007, 0.022), vec3(0.025, 0.020, 0.080), clamp(d.y * 1.4 + 0.35, 0.0, 1.0));
  vec3 c = sky;
  if (d.y < -0.002 && eye.y > 0.0) {
    float t = -eye.y / d.y;
    vec2 g = (eye.xz + t * d.xz) / 0.8;
    vec2 w = max(fwidth(g), vec2(1e-4));
    vec2 a = abs(fract(g - 0.5) - 0.5) / w;
    float line = 1.0 - min(min(a.x, a.y), 1.0);
    float fade = exp(-t * 0.12);
    c = mix(vec3(0.004, 0.005, 0.016), sky, 0.35) + vec3(0.035, 0.050, 0.180) * line * fade;
  }
  color = vec4(c, 1.0);
})";
const char* kVeilFs = R"(#version 300 es
precision mediump float;
uniform float alpha;
in vec2 ndc;
out vec4 color;
void main() { color = vec4(0.0, 0.0, 0.0, alpha); })";
const char* kRayVs = R"(#version 300 es
uniform vec4 pts[4];
out float k;
void main() { k = gl_VertexID < 2 ? 0.0 : 1.0; gl_Position = pts[gl_VertexID]; })";
const char* kRayFs = R"(#version 300 es
precision mediump float;
in float k;
out vec4 color;
void main() { float a = mix(0.85, 0.25, k); color = vec4(vec3(0.20, 0.26, 1.0) * a, a); })";

GLuint Program(const char* vs, const char* fs) {
  auto compile = [](GLenum type, const char* src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
      char log[1024];
      glGetShaderInfoLog(s, sizeof log, nullptr, log);
      LOGE("scene shader: %s", log);
    }
    return s;
  };
  GLuint p = glCreateProgram();
  glAttachShader(p, compile(GL_VERTEX_SHADER, vs));
  glAttachShader(p, compile(GL_FRAGMENT_SHADER, fs));
  glLinkProgram(p);
  GLint ok = 0;
  glGetProgramiv(p, GL_LINK_STATUS, &ok);
  return ok ? p : 0;
}

XrVector3f Rot(const XrQuaternionf& q, const XrVector3f& v) {
  XrVector3f u{q.x, q.y, q.z};
  auto cross = [](const XrVector3f& a, const XrVector3f& b) {
    return XrVector3f{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
  };
  XrVector3f t = cross(u, v);
  t = {2 * t.x, 2 * t.y, 2 * t.z};
  XrVector3f c = cross(u, t);
  return {v.x + q.w * t.x + c.x, v.y + q.w * t.y + c.y, v.z + q.w * t.z + c.z};
}

}  // namespace

bool Scene::Init() {
  room_ = Program(kFullVs, kRoomFs);
  veil_ = Program(kFullVs, kVeilFs);
  ray_ = Program(kRayVs, kRayFs);
  glGenVertexArrays(1, &vao_);
  return room_ && veil_ && ray_;
}

void Scene::DrawRoom(const XrPosef& eye, const XrFovf& fov) {
  glDisable(GL_BLEND);
  glUseProgram(room_);
  glUniform4f(glGetUniformLocation(room_, "tans"), std::tan(fov.angleLeft), std::tan(fov.angleRight),
              std::tan(fov.angleDown), std::tan(fov.angleUp));
  const auto& q = eye.orientation;
  glUniform4f(glGetUniformLocation(room_, "q"), q.x, q.y, q.z, q.w);
  glUniform3f(glGetUniformLocation(room_, "eye"), eye.position.x, eye.position.y, eye.position.z);
  glBindVertexArray(vao_);
  glDrawArrays(GL_TRIANGLES, 0, 3);
}

void Scene::DrawVeil(float alpha) {
  glEnable(GL_BLEND);
  glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
  glUseProgram(veil_);
  glUniform1f(glGetUniformLocation(veil_, "alpha"), alpha);
  glBindVertexArray(vao_);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  glDisable(GL_BLEND);
}

void Scene::DrawRay(const XrPosef& eye, const XrFovf& fov, const XrVector3f& from, const XrVector3f& to) {
  XrQuaternionf inv{-eye.orientation.x, -eye.orientation.y, -eye.orientation.z, eye.orientation.w};
  auto view = [&](const XrVector3f& p) {
    return Rot(inv, {p.x - eye.position.x, p.y - eye.position.y, p.z - eye.position.z});
  };
  XrVector3f a = view(from), b = view(to);
  if (a.z > -0.02f || b.z > -0.02f) return;   // behind or too close to the eye: not worth clipping
  XrVector3f d{b.x - a.x, b.y - a.y, b.z - a.z}, m{a.x + b.x, a.y + b.y, a.z + b.z};
  XrVector3f s{d.y * m.z - d.z * m.y, d.z * m.x - d.x * m.z, d.x * m.y - d.y * m.x};   // across the ray, facing the eye
  float n = std::sqrt(s.x * s.x + s.y * s.y + s.z * s.z);
  if (n < 1e-6f) return;
  const float half = 0.0025f;
  s = {s.x / n * half, s.y / n * half, s.z / n * half};
  float tl = std::tan(fov.angleLeft), tr = std::tan(fov.angleRight), td = std::tan(fov.angleDown),
        tu = std::tan(fov.angleUp);
  float pts[16];
  const XrVector3f v[4] = {{a.x + s.x, a.y + s.y, a.z + s.z}, {a.x - s.x, a.y - s.y, a.z - s.z},
                           {b.x + s.x, b.y + s.y, b.z + s.z}, {b.x - s.x, b.y - s.y, b.z - s.z}};
  for (int i = 0; i < 4; i++) {
    float w = -v[i].z;
    float x = (v[i].x / w - (tr + tl) / 2) * 2 / (tr - tl);
    float y = (v[i].y / w - (tu + td) / 2) * 2 / (tu - td);
    pts[4 * i] = x * w;
    pts[4 * i + 1] = y * w;
    pts[4 * i + 2] = 0;
    pts[4 * i + 3] = w;
  }
  glEnable(GL_BLEND);
  glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
  glUseProgram(ray_);
  glUniform4fv(glGetUniformLocation(ray_, "pts"), 4, pts);
  glBindVertexArray(vao_);
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  glDisable(GL_BLEND);
}
