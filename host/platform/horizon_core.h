#pragma once
// Horizon OS's platform client core → __native.platform.rateAndReview (horizon_core.cpp). Android only.
#include <v8.h>

namespace host {
struct HostServices;
// Adds the native to __native.platform, for a game with host.json platform.rateAndReview.
void installHorizonCore(v8::Local<v8::Context> ctx, v8::Local<v8::Object> platform, HostServices& svc);
// Settles what the core has answered; once per loop turn, on the JS thread (platformTick).
void horizonCoreTick(HostServices& svc);
}  // namespace host
