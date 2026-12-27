#pragma once
// The frame's list of compositor layers as the page's runtime sends it (runtime/src/webxr/layers.js submitLayers ->
// __native.xr.setLayers -> OpenXrDevice::setAuxOrder), and the checks every number of it passes before the
// compositor sees it. No OpenXR or GL here: tests/layers_test.cpp runs the checks.
//
// One entry is kAuxStride floats: [0] id (0: the projection layer) [1] space (0 base, 1 view) [2] flags (kAuxBlend:
// blend by the texture's premultiplied alpha; kAuxRedrawn: the page drew the layer's texture in this frame;
// kAuxUnlisted: drawn but not in the page's list, so not shown) [3..5] position [6..9] orientation x y z w, then per
// kind: equirect [10] radius [11] centralHorizontalAngle [12] upperVerticalAngle [13] lowerVerticalAngle;
// quad [10] width [11] height (metres, whole extents); cylinder [10] radius [11] centralAngle [12] aspectRatio;
// then [14] how the layer's views share its image (IWER's XRHostLayerLayout): kAuxMono one view for both eyes;
// kAuxLeftRight the left eye in the left half; kAuxTopBottom the left eye in the upper half (GL rows: the higher
// ones); kAuxArray the left eye in array layer 0 of two.
#include <cmath>
namespace host {
enum : int { kAuxEquirect = 1, kAuxQuad = 2, kAuxCylinder = 3, kAuxStride = 16, kAuxMax = 8 };
enum : int { kAuxBlend = 1, kAuxRedrawn = 4, kAuxUnlisted = 8 };
enum : int { kAuxMono = 0, kAuxLeftRight = 1, kAuxTopBottom = 2, kAuxArray = 3 };

// A float of the list as an id, a layout or a bit set: -1 for anything that is not one (NaN, negative, huge; a cast
// of those is undefined behaviour).
inline int auxInt(float v) { return v >= 0 && v < 16777216.f ? (int)v : -1; }
// w[0..6]: position, orientation -> out, the quaternion normalised. False for a pose the compositor would refuse
// (xrEndFrame then fails for the whole frame, the projection layer included): not finite, out of any room's reach,
// or no rotation at all.
inline bool auxPose(const float* w, float out[7]) {
  for (int i = 0; i < 7; ++i) if (!std::isfinite(w[i])) return false;
  if (std::fabs(w[0]) > 1e5f || std::fabs(w[1]) > 1e5f || std::fabs(w[2]) > 1e5f) return false;
  const float len = std::sqrt(w[3] * w[3] + w[4] * w[4] + w[5] * w[5] + w[6] * w[6]);
  if (!(len > 1e-3f) || !(len < 1e3f)) return false;
  out[0] = w[0]; out[1] = w[1]; out[2] = w[2];
  out[3] = w[3] / len; out[4] = w[4] / len; out[5] = w[5] / len; out[6] = w[6] / len;
  return true;
}
// w[0..3]: the kind's own numbers (entries [10..13]). A radius of 0 is OpenXR's "infinitely far".
inline bool auxShape(int kind, const float* w) {
  const float pi = 3.14159265f, slack = 1e-3f;
  for (int i = 0; i < 4; ++i) if (!std::isfinite(w[i])) return false;
  if (kind == kAuxQuad) return w[0] > 0 && w[1] > 0 && w[0] < 1e5f && w[1] < 1e5f;
  if (kind == kAuxCylinder) return w[0] >= 0 && w[0] < 1e5f && w[1] > 0 && w[1] <= 2 * pi + slack && w[2] > 0 && w[2] < 1e5f;
  if (kind == kAuxEquirect) return w[0] >= 0 && w[0] < 1e5f && w[1] > 0 && w[1] <= 2 * pi + slack && w[2] <= pi / 2 + slack && w[3] >= -pi / 2 - slack && w[3] < w[2];
  return false;
}
// The layout fits the image: its two halves are whole pixels, a texture array has its two layers.
inline bool auxLayout(int layout, int width, int height, int depth) {
  return layout == kAuxMono || (layout == kAuxLeftRight && !(width & 1)) || (layout == kAuxTopBottom && !(height & 1)) || (layout == kAuxArray && depth == 2);
}
}  // namespace host
