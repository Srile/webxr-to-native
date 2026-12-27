#undef NDEBUG  // the checks are asserts: they must run in the Release build CI makes too
#include "js/gc_policy.h"
#include <cassert>
#include <cstdio>
#include <string>

int main() {
  using namespace host;
  {  // a game that sets nothing: main's young generation and thresholds, nothing new switched on, and the V8 flag
     // string it always had (the string is part of the code-cache key: a change recompiles every installed app once)
    GcPolicyConfig def;
    assert(def.enabled && def.semiSpaceMB == 16 && def.minorFraction == 0.25 && def.idle && def.idleMarginMs == 2.0);
    assert(def.memoryReducer && def.pumpBudgetMs == 0.0 && def.initialOldMB == 0 && def.flags.empty());
    assert(buildV8GcFlags(def, "__wxhGc") == "--expose-gc --expose-gc-as=__wxhGc");
  }
  {  // gc.memoryReducer false adds the flag; gc.flags come last, so they win
    GcPolicyConfig c; c.memoryReducer = false;
    assert(buildV8GcFlags(c, "__wxhGc") == "--expose-gc --expose-gc-as=__wxhGc --no-memory-reducer");
    c.flags = "--memory-reducer --trace-gc";
    assert(buildV8GcFlags(c, "__wxhGc") == "--expose-gc --expose-gc-as=__wxhGc --no-memory-reducer --memory-reducer --trace-gc");
    c.flags.clear(); c.minorFraction = -1;  // no forced scavenge: no --expose-gc
    assert(buildV8GcFlags(c, "__wxhGc") == "--no-memory-reducer");
  }
  {  // gc.enabled false is V8's defaults: only the flags the game wrote itself
    GcPolicyConfig c; c.enabled = false; c.memoryReducer = false;
    assert(buildV8GcFlags(c, "__wxhGc").empty());
    c.flags = "--trace-gc";
    assert(buildV8GcFlags(c, "__wxhGc") == "--trace-gc");
  }
  {  // the second pump of a tick: no budget = no limit (0), some left = that much, spent = microtasks only (-1)
    assert(remainingPumpBudget(0.0, 0.0) == 0.0 && remainingPumpBudget(0.0, 12.5) == 0.0 && remainingPumpBudget(-1.0, 1.0) == 0.0);
    assert(remainingPumpBudget(2.0, 0.5) == 1.5 && remainingPumpBudget(2.0, -1.0) == 2.0);
    assert(remainingPumpBudget(2.0, 1.96) == -1.0 && remainingPumpBudget(2.0, 2.0) == -1.0 && remainingPumpBudget(2.0, 5.0) == -1.0);
  }
  puts("gc_policy_test ok"); return 0;
}
