#pragma once
// Pure C++17 V8 GC policy configuration and flag/budget helpers (no V8 headers;
// directly unit-tested by host/tests/gc_policy_test.cpp).
#include <algorithm>
#include <string>

namespace host {

struct GcPolicyConfig {
  bool enabled = true;         // host.json gc.enabled: false = V8 defaults, counters only
  int semiSpaceMB = 32;        // gc.semiSpaceMB: young generation = 3 x this (two semi-spaces + new large-object space)
  int initialOldMB = 512;      // gc.initialOldMB: initial old-generation headroom to avoid startup mark-compact storms (0 = V8 default)
  double minorFraction = 0.75; // gc.minorAfterSubmit: scavenge after submit when new space is fuller than this (0 = every frame, <0 off)
  bool idle = true;            // gc.idle: hand the post-submit slack to V8
  double idleMarginMs = 2.0;   // gc.idleMarginMs: stop this long before the predicted xrWaitFrame wake
  bool memoryReducer = false;  // gc.memoryReducer: V8 idle MemoryReducer (false = --no-memory-reducer; avoids mid-session compact + heap shrink stalls)
  double pumpBudgetMs = 2.0;   // gc.pumpBudgetMs: per-frame XR V8 foreground task pump cap in ms (0 = unlimited; paces incremental marking steps)
  std::string flags;           // gc.flags: extra V8 flags, appended last (they win)
};

inline std::string buildV8GcFlags(const GcPolicyConfig& c, const char* gcGlobal) {
  std::string f;
  auto add = [&](const char* s) {
    if (!s || !*s) return;
    if (!f.empty()) f += ' ';
    f += s;
  };
  // Disable V8's idle MemoryReducer by default during XR play: it otherwise triggers a deterministic
  // 280-575 ms stop-the-world Mark-Compact (reduce) ~100 s into a session and shrinks the old-space limit
  // down onto the live set, causing follow-up mark-compact hitches.
  if (c.enabled) {
    if (!c.memoryReducer) add("--no-memory-reducer");
    if (c.minorFraction >= 0 && gcGlobal && *gcGlobal) {
      std::string expose = "--expose-gc --expose-gc-as=";
      expose += gcGlobal;
      add(expose.c_str());
    }
  }
  if (!c.flags.empty()) add(c.flags.c_str());
  return f;
}

// Computes the second-pass V8 foreground task pump budget after the first pass consumed `usedMs` of
// `frameBudgetMs`. Returns 0.0 when unlimited (`frameBudgetMs <= 0`), remaining ms when budget remains,
// or -1.0 when the foreground-task budget is exhausted (run microtask checkpoint only).
inline double remainingPumpBudget(double frameBudgetMs, double usedMs) {
  if (frameBudgetMs <= 0.0) return 0.0;
  const double left = frameBudgetMs - std::max(0.0, usedMs);
  return left > 0.05 ? left : -1.0;
}

}  // namespace host
