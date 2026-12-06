// What the headset draws around the panel: a dark room with a floor grid when no picture comes from the PC, a dim
// veil over the game while the menu is open, and the controller ray.
#pragma once
#include <GLES3/gl3.h>

#define XR_USE_GRAPHICS_API_OPENGL_ES
#include <openxr/openxr.h>

class Scene {
 public:
  bool Init();
  // eye: the eye's pose in the base (stage) space, fov its field of view. Draws into the bound framebuffer.
  void DrawRoom(const XrPosef& eye, const XrFovf& fov);
  void DrawVeil(float alpha);
  void DrawRay(const XrPosef& eye, const XrFovf& fov, const XrVector3f& from, const XrVector3f& to);

 private:
  GLuint room_ = 0, veil_ = 0, ray_ = 0, vao_ = 0;
};
