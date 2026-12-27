// The checks a compositor layer's numbers pass before the compositor sees them (xr/xr_layer_record.h): one bad
// layer in xrEndFrame fails the whole frame, every frame, so a layer that fails a check is left out instead.
#include "xr/xr_layer_record.h"
#include <cassert>
#include <cstdio>
#include <limits>

using namespace host;

int main() {
  const float nan = std::numeric_limits<float>::quiet_NaN(), inf = std::numeric_limits<float>::infinity();
  float out[7];

  // ids, layouts and flags arrive as floats
  assert(auxInt(0) == 0 && auxInt(7) == 7 && auxInt(7.9f) == 7);
  assert(auxInt(nan) == -1 && auxInt(inf) == -1 && auxInt(-inf) == -1 && auxInt(-1) == -1 && auxInt(3e9f) == -1 && auxInt(1e30f) == -1);

  // a pose: finite, within reach, a rotation; the quaternion comes out normalised
  const float ok[7] = {1, 2, -3, 0, 0, 0, 1};
  assert(auxPose(ok, out) && out[0] == 1 && out[1] == 2 && out[2] == -3 && out[6] == 1);
  const float scaled[7] = {0, 0, 0, 0, 2, 0, 2};
  assert(auxPose(scaled, out) && std::fabs(out[4] - 0.70710678f) < 1e-6f && std::fabs(out[6] - 0.70710678f) < 1e-6f);
  for (int i = 0; i < 7; ++i) {
    float p[7] = {1, 2, -3, 0, 0, 0, 1};
    p[i] = nan; assert(!auxPose(p, out));
    p[i] = inf; assert(!auxPose(p, out));
    p[i] = -inf; assert(!auxPose(p, out));
  }
  const float zeroQuat[7] = {0, 0, 0, 0, 0, 0, 0};
  assert(!auxPose(zeroQuat, out));
  const float far[7] = {0, 1e9f, 0, 0, 0, 0, 1};
  assert(!auxPose(far, out));
  const float hugeQuat[7] = {0, 0, 0, 1e20f, 0, 0, 1e20f};  // its length overflows
  assert(!auxPose(hugeQuat, out));

  // shapes
  const float pi = 3.14159265f;
  { const float q[4] = {1.6f, 0.8f, 0, 0}; assert(auxShape(kAuxQuad, q)); }
  { const float q[4] = {0, 0.8f, 0, 0}; assert(!auxShape(kAuxQuad, q)); }
  { const float q[4] = {1.6f, -0.8f, 0, 0}; assert(!auxShape(kAuxQuad, q)); }
  { const float q[4] = {nan, 0.8f, 0, 0}; assert(!auxShape(kAuxQuad, q)); }
  { const float q[4] = {1.6f, inf, 0, 0}; assert(!auxShape(kAuxQuad, q)); }
  { const float c[4] = {2, 0.78539f, 2, 0}; assert(auxShape(kAuxCylinder, c)); }
  { const float c[4] = {0, 2 * pi, 16, 0}; assert(auxShape(kAuxCylinder, c)); }      // radius 0: infinitely far
  { const float c[4] = {-1, 0.78539f, 2, 0}; assert(!auxShape(kAuxCylinder, c)); }
  { const float c[4] = {2, 0, 2, 0}; assert(!auxShape(kAuxCylinder, c)); }
  { const float c[4] = {2, 7, 2, 0}; assert(!auxShape(kAuxCylinder, c)); }
  { const float c[4] = {2, 0.78539f, 0, 0}; assert(!auxShape(kAuxCylinder, c)); }
  { const float c[4] = {2, 0.78539f, nan, 0}; assert(!auxShape(kAuxCylinder, c)); }
  { const float e[4] = {0, 2 * pi, pi / 2, -pi / 2}; assert(auxShape(kAuxEquirect, e)); }  // the whole sphere, as float32 has it
  { const float e[4] = {5, pi, 0.5f, -0.5f}; assert(auxShape(kAuxEquirect, e)); }
  { const float e[4] = {0, 2 * pi, -0.5f, 0.5f}; assert(!auxShape(kAuxEquirect, e)); }    // upper under lower
  { const float e[4] = {0, 2 * pi, 2, -2}; assert(!auxShape(kAuxEquirect, e)); }
  { const float e[4] = {0, nan, pi / 2, -pi / 2}; assert(!auxShape(kAuxEquirect, e)); }
  { const float e[4] = {-1, 2 * pi, pi / 2, -pi / 2}; assert(!auxShape(kAuxEquirect, e)); }
  { const float x[4] = {1, 1, 1, 1}; assert(!auxShape(0, x) && !auxShape(9, x)); }

  // layouts against the image
  assert(auxLayout(kAuxMono, 1023, 511, 1));
  assert(auxLayout(kAuxLeftRight, 2048, 511, 1) && !auxLayout(kAuxLeftRight, 2047, 512, 1));
  assert(auxLayout(kAuxTopBottom, 1023, 1024, 1) && !auxLayout(kAuxTopBottom, 1024, 1023, 1));
  assert(auxLayout(kAuxArray, 512, 512, 2) && !auxLayout(kAuxArray, 512, 512, 1));
  assert(!auxLayout(-1, 512, 512, 1) && !auxLayout(4, 512, 512, 2));

  printf("layers_test: ok\n");
  return 0;
}
