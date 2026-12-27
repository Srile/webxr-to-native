#include "js/gc_policy.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>

#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "gc_policy_test: FAILED %s (line %d)\n", #c, __LINE__); return 1; } } while (0)

int main() {
  using namespace host;

  // Defaults: MemoryReducer disabled, 2.0 ms XR foreground pump budget, 32 MB semi-space, 512 MB initial old.
  GcPolicyConfig def;
  CHECK(def.enabled == true);
  CHECK(def.memoryReducer == false);
  CHECK(std::fabs(def.pumpBudgetMs - 2.0) < 1e-9);
  CHECK(def.semiSpaceMB == 32);
  CHECK(def.initialOldMB == 512);
  CHECK(std::fabs(def.minorFraction - 0.75) < 1e-9);

  // Default V8 flags disable MemoryReducer and expose private GC global for post-submit minor GC.
  const std::string fDef = buildV8GcFlags(def, "__wxhGc");
  CHECK(fDef == "--no-memory-reducer --expose-gc --expose-gc-as=__wxhGc");

  // Re-enabling MemoryReducer via config omits --no-memory-reducer.
  GcPolicyConfig withMr = def;
  withMr.memoryReducer = true;
  CHECK(buildV8GcFlags(withMr, "__wxhGc") == "--expose-gc --expose-gc-as=__wxhGc");

  // Disabling forced minor GC omits --expose-gc while keeping --no-memory-reducer.
  GcPolicyConfig noMinor = def;
  noMinor.minorFraction = -1.0;
  CHECK(buildV8GcFlags(noMinor, "__wxhGc") == "--no-memory-reducer");

  // Explicit gc.flags append last so they win over defaults.
  GcPolicyConfig overrideFlags = def;
  overrideFlags.flags = "--memory-reducer --trace-gc";
  CHECK(buildV8GcFlags(overrideFlags, "__wxhGc") ==
        "--no-memory-reducer --expose-gc --expose-gc-as=__wxhGc --memory-reducer --trace-gc");

  // gc.enabled = false emits no default flags, only explicit gc.flags.
  GcPolicyConfig disabled = def;
  disabled.enabled = false;
  CHECK(buildV8GcFlags(disabled, "__wxhGc").empty());
  disabled.flags = "--trace-gc";
  CHECK(buildV8GcFlags(disabled, "__wxhGc") == "--trace-gc");

  // Pump budget calculation: unlimited (<= 0) stays unlimited (0.0); spent budget returns -1.0 (microtasks only).
  CHECK(remainingPumpBudget(0.0, 0.0) == 0.0);
  CHECK(remainingPumpBudget(0.0, 12.5) == 0.0);
  CHECK(remainingPumpBudget(-1.0, 1.0) == 0.0);
  CHECK(std::fabs(remainingPumpBudget(2.0, 0.5) - 1.5) < 1e-9);
  CHECK(std::fabs(remainingPumpBudget(2.0, -1.0) - 2.0) < 1e-9);
  CHECK(remainingPumpBudget(2.0, 1.96) == -1.0);
  CHECK(remainingPumpBudget(2.0, 2.0) == -1.0);
  CHECK(remainingPumpBudget(2.0, 5.0) == -1.0);

  std::printf("gc_policy_test: ok\n");
  return 0;
}
