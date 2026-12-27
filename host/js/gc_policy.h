#pragma once
// Pure C++17 V8 GC policy configuration and flag/budget helpers (no V8 headers;
// directly unit-tested by host/tests/gc_policy_test.cpp).
#include <algorithm>
#include <string>

namespace host {

struct GcPolicyConfig {
  bool enabled = true;         // host.json gc.enabled: false = V8 defaults, counters only
  int semiSpaceMB = 16;        // gc.semiSpaceMB: young generation = 3 x this (two semi-spaces + new large-object space)
  int initialOldMB = 0;        // gc.initialOldMB: the old generation's first limit (0 = V8's). V8 lowers it again after the
                               // first scavenges; only its own --initial-old-space-size (gc.flags) pins it
  double minorFraction = 0.25; // gc.minorAfterSubmit: scavenge after submit when new space is fuller than this (0 = every frame, <0 off)
  bool idle = true;            // gc.idle: hand the post-submit slack to V8
  double idleMarginMs = 2.0;   // gc.idleMarginMs: stop this long before the predicted xrWaitFrame wake
  bool memoryReducer = true;   // gc.memoryReducer: false = --no-memory-reducer (no idle-time mark-compact that shrinks the heap)
  double pumpBudgetMs = 0.0;   // gc.pumpBudgetMs: XR frames: the most V8 foreground-task time per frame (0 = all that is queued)
  std::string flags;           // gc.flags: extra V8 flags, appended last (they win)
};

// The V8 flag string. It is part of the code-cache key (app/host.cpp), so a game that sets none of the keys must
// get the string it always got: "--expose-gc --expose-gc-as=<gcGlobal>".
inline std::string buildV8GcFlags(const GcPolicyConfig& c, const char* gcGlobal) {
  std::string f;
  // RequestGarbageCollectionForTesting CHECKs FLAG_expose_gc; the private name keeps `gc` off the page's global.
  if (c.enabled && c.minorFraction >= 0) { f += "--expose-gc --expose-gc-as="; f += gcGlobal; }
  if (c.enabled && !c.memoryReducer) { if (!f.empty()) f += ' '; f += "--no-memory-reducer"; }
  if (!c.flags.empty()) { if (!f.empty()) f += ' '; f += c.flags; }
  return f;
}

// A tick pumps V8's foreground tasks twice, around the loop's pass; they share gc.pumpBudgetMs. What the second
// pump may use after the first took `usedMs`: 0 = no limit (no budget set), -1 = nothing left (microtasks only).
inline double remainingPumpBudget(double frameBudgetMs, double usedMs) {
  if (frameBudgetMs <= 0.0) return 0.0;
  const double left = frameBudgetMs - std::max(0.0, usedMs);
  return left > 0.05 ? left : -1.0;
}

}  // namespace host
