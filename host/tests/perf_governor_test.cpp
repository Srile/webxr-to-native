// Host unit tests for XR_EXT_performance_settings dwell hysteresis, oscillation backoff, thermal caps,
// subImage.imageRect dynamic scaling, XR_META_performance_metrics GPU gating & sentinel clamping, and
// XR_FB_composition_layer_settings sharpening policy (host/xr/perf_governor.h).
#include "xr/perf_governor.h"
#include <cassert>
#include <cstdio>
#include <limits>

using host::PerfConfig;
using host::PerfGovernor;

static constexpr int64_t kPeriodNs = 11111111;  // 90 Hz

static PerfGovernor::StepResult runWindow(PerfGovernor& gov, int64_t& t, int frames, int misses, float gpuMs = -1.0f) {
  PerfGovernor::StepResult last{};
  for (int i = 0; i < frames; ++i) {
    t += (i < misses) ? (kPeriodNs * 2) : kPeriodNs;
    last = gov.onFrame(t, kPeriodNs, true, true, gpuMs);
  }
  return last;
}

// The hysteresis a game asks for in host.json (xr.perf.stableWindows / stableMissRatio / backoffStep): not the default.
static PerfConfig tuned() {
  PerfConfig cfg;
  cfg.stableWindows = 20;
  cfg.stableMissRatio = 0.012f;
  cfg.backoffStep = 10;
  return cfg;
}

int main() {
  // 0. A default config is the governor the host had before this file: BOOST over a window with 5% of its frames
  // missed, back after 5 windows under that ratio in a row (4 misses in 90 still count as stable), no backoff, and no
  // GPU gate even when frame times say the GPU is at its budget.
  {
    PerfGovernor gov;
    PerfConfig cfg;
    assert(cfg.enabled && cfg.adaptive && cfg.startLevel == host::kPerfLevelSustainedHigh);
    assert(cfg.window == 90 && cfg.missRatio == 0.05f && cfg.stableWindows == 5);
    assert(cfg.stableMissRatio < 0.0f && cfg.backoffStep == 0 && !cfg.metrics && !cfg.gpuGate && !cfg.dynamicScale.enabled);
    assert(cfg.dynamicScale.sharpen == host::SharpenMode::kOff);
    gov.setConfig(cfg);
    gov.resetSession();
    int64_t t = 100000000;
    assert(runWindow(gov, t, 90, 3).action == PerfGovernor::Action::kNone && !gov.boosted());
    assert(runWindow(gov, t, 90, 4).action == PerfGovernor::Action::kBoost);
    for (int w = 0; w < 4; ++w) assert(runWindow(gov, t, 90, 3, 10.5f).action == PerfGovernor::Action::kNone && gov.boosted());
    auto r = runWindow(gov, t, 90, 3, 10.5f);  // 10.5 ms of GPU in an 11.1 ms frame: saturated, and not looked at
    assert(r.action == PerfGovernor::Action::kStepDown && r.stableCount == 5 && !r.heldOut && !gov.boosted());
    // a bad window while boosted restarts the count; a re-boost right after a downshift asks for no longer dwell
    assert(runWindow(gov, t, 90, 9).action == PerfGovernor::Action::kBoost && gov.requiredStableWindows() == 5);
    for (int w = 0; w < 3; ++w) assert(runWindow(gov, t, 90, 0).action == PerfGovernor::Action::kNone);
    assert(runWindow(gov, t, 90, 4).action == PerfGovernor::Action::kNone && gov.boosted());
    for (int w = 0; w < 4; ++w) assert(runWindow(gov, t, 90, 0).action == PerfGovernor::Action::kNone);
    assert(runWindow(gov, t, 90, 0).action == PerfGovernor::Action::kStepDown);
    assert(gov.currentScale() == 1.0f);
  }

  // 1. Tuned: escalates on >= 5% misses, and requires 20 clean (<= 1/90) windows to step down.
  {
    PerfGovernor gov;
    PerfConfig cfg = tuned();
    assert(cfg.maxStableWindows == 60);
    gov.setConfig(cfg);
    gov.resetSession();

    assert(!gov.boosted());
    assert(gov.desiredLevel(0, host::kPerfLevelBoost) == host::kPerfLevelSustainedHigh);
    assert(gov.desiredLevel(1, host::kPerfLevelBoost) == host::kPerfLevelSustainedHigh);

    int64_t t = 100000000;
    auto r = runWindow(gov, t, 90, 5);
    assert(r.action == PerfGovernor::Action::kBoost);
    assert(gov.boosted());
    assert(gov.desiredLevel(0, host::kPerfLevelBoost) == host::kPerfLevelBoost);
    assert(gov.desiredLevel(1, host::kPerfLevelBoost) == host::kPerfLevelBoost);

    // 5 clean windows must NOT step down.
    for (int w = 0; w < 5; ++w) {
      r = runWindow(gov, t, 90, 0);
      assert(r.action == PerfGovernor::Action::kNone);
      assert(gov.boosted());
    }

    // Intermediate pressure (2 misses/90 > stableMissRatio 1/90) resets clean streak.
    for (int w = 0; w < 14; ++w) {
      r = runWindow(gov, t, 90, 1);
      assert(r.action == PerfGovernor::Action::kNone);
    }
    r = runWindow(gov, t, 90, 2);
    assert(r.action == PerfGovernor::Action::kNone);
    assert(gov.boosted());

    // After resetting the streak, 19 clean windows still hold BOOST; the 20th steps down to SH.
    for (int w = 0; w < 19; ++w) {
      r = runWindow(gov, t, 90, 0);
      assert(r.action == PerfGovernor::Action::kNone);
      assert(gov.boosted());
    }
    r = runWindow(gov, t, 90, 0);
    assert(r.action == PerfGovernor::Action::kStepDown);
    assert(r.stableCount == 20);
    assert(!gov.boosted());
    assert(gov.desiredLevel(0, host::kPerfLevelBoost) == host::kPerfLevelSustainedHigh);
  }

  // 2. Oscillation backoff: re-boosting within relockWindows extends dwell 20 -> 30 and decays after sustained clean SH.
  {
    PerfGovernor gov;
    PerfConfig cfg = tuned();
    gov.setConfig(cfg);
    gov.resetSession();
    int64_t t = 100000000;
    assert(runWindow(gov, t, 90, 6).action == PerfGovernor::Action::kBoost);
    for (int w = 0; w < 19; ++w) assert(runWindow(gov, t, 90, 0).action == PerfGovernor::Action::kNone);
    assert(runWindow(gov, t, 90, 0).action == PerfGovernor::Action::kStepDown);
    assert(gov.requiredStableWindows() == 20);

    auto r = runWindow(gov, t, 90, 6);
    assert(r.action == PerfGovernor::Action::kBoost);
    assert(r.oscillated);
    assert(r.nextRequiredStable == 30);
    assert(gov.requiredStableWindows() == 30);

    for (int w = 0; w < 29; ++w) assert(runWindow(gov, t, 90, 0).action == PerfGovernor::Action::kNone);
    r = runWindow(gov, t, 90, 0);
    assert(r.action == PerfGovernor::Action::kStepDown);
    assert(r.stableCount == 30);

    for (int w = 0; w < 30; ++w) assert(runWindow(gov, t, 90, 0).action == PerfGovernor::Action::kNone);
    assert(gov.requiredStableWindows() == 20);
  }

  // 3. Thermal cap always overrides BOOST, and boostGpu=false keeps GPU at startLevel.
  {
    PerfGovernor gov;
    PerfConfig cfg;
    cfg.boostGpu = false;
    gov.setConfig(cfg);
    gov.resetSession();
    int64_t t = 100000000;
    assert(runWindow(gov, t, 90, 8).action == PerfGovernor::Action::kBoost);
    assert(gov.desiredLevel(0, host::kPerfLevelBoost) == host::kPerfLevelBoost);
    assert(gov.desiredLevel(1, host::kPerfLevelBoost) == host::kPerfLevelSustainedHigh);
    assert(gov.desiredLevel(0, host::kPerfLevelSustainedHigh) == host::kPerfLevelSustainedHigh);
    assert(gov.desiredLevel(0, host::kPerfLevelSustainedLow) == host::kPerfLevelSustainedLow);
  }

  // 4. System UI / unfocused frames reset lastPredicted_ so returning does not count false misses.
  {
    PerfGovernor gov;
    gov.setConfig(PerfConfig{});
    gov.resetSession();
    gov.onFrame(100000000, kPeriodNs, true, true);
    gov.onFrame(100000000 + kPeriodNs * 10, kPeriodNs, false, true);
    gov.onFrame(100000000 + kPeriodNs * 20, kPeriodNs, true, true);
    assert(gov.takeMissesStat() == 0);
  }

  // 5. alignScaledExtent: exact at 1.0x, rounded to multiple of 16 below 1.0x, safely clamped.
  {
    assert(host::alignScaledExtent(2064, 1.0f, 16) == 2064);
    assert(host::alignScaledExtent(2208, 1.0f, 16) == 2208);
    assert(host::alignScaledExtent(2064, 0.80f, 16) == 1648);
    assert(host::alignScaledExtent(2208, 0.80f, 16) == 1760);
    assert(host::alignScaledExtent(1680, 0.80f, 16) == 1344);
    assert(host::alignScaledExtent(1760, 0.80f, 16) == 1408);
    assert(host::alignScaledExtent(1680, 0.90f, 16) % 16 == 0);
    assert(host::alignScaledExtent(1680, 0.78f, 16) % 16 == 0);
    assert(host::alignScaledExtent(1680, 0.10f, 16) == host::alignScaledExtent(1680, 0.50f, 16));
  }

  // 6. Dynamic scale stays pinned at 1.0x without GPU timing, whatever is missed: a page held at half rate by its
  // CPU misses every frame and keeps its resolution.
  {
    PerfGovernor gov;
    PerfConfig cfg;
    cfg.dynamicScale.enabled = true;
    gov.setConfig(cfg);
    gov.resetSession();
    int64_t t = 100000000;
    auto r = runWindow(gov, t, 90, 6);
    assert(r.action == PerfGovernor::Action::kBoost);
    assert(!r.scaleChanged && gov.currentScale() == 1.0f);
    for (int w = 0; w < 6; ++w) {
      assert(!runWindow(gov, t, 90, 6).scaleChanged && gov.currentScale() == 1.0f);
    }
    assert(!runWindow(gov, t, 90, 15).scaleChanged);
    assert(!runWindow(gov, t, 90, 15).scaleChanged);
    assert(gov.currentScale() == 1.0f);
    for (int w = 0; w < 30; ++w) assert(!runWindow(gov, t, 90, 89).scaleChanged && gov.boosted());
    for (int w = 0; w < 30; ++w) assert(!runWindow(gov, t, 90, 89, 4.0f).scaleChanged);  // measured: the GPU idles
    assert(gov.currentScale() == 1.0f && gov.scaleIndex() == 0);
    assert(!runWindow(gov, t, 90, 0).scaleChanged && gov.currentScale() == 1.0f);
  }

  // 7. Sustained misses at BOOST with the GPU at its budget (10.2 of 11.1 ms) step scale down 1.0 -> 0.90 -> 0.82 -> 0.78, hold BOOST until 1.0x, and back off on oscillation.
  {
    PerfGovernor gov;
    PerfConfig cfg;
    cfg.dynamicScale.enabled = true;
    cfg.dynamicScale.steps = {1.0f, 0.90f, 0.82f, 0.78f};
    cfg.dynamicScale.downWindows = 3;
    cfg.dynamicScale.upWindows = 15;
    cfg.dynamicScale.backoffStep = 10;
    cfg.dynamicScale.maxUpWindows = 45;
    gov.setConfig(cfg);
    gov.resetSession();
    int64_t t = 100000000;

    assert(runWindow(gov, t, 90, 6, 10.2f).action == PerfGovernor::Action::kBoost);
    assert(gov.currentScale() == 1.0f);

    assert(!runWindow(gov, t, 90, 15, 10.2f).scaleChanged);
    assert(!runWindow(gov, t, 90, 15, 10.2f).scaleChanged);
    auto r = runWindow(gov, t, 90, 15, 10.2f);
    assert(r.scaleChanged && r.scale > 0.89f && r.scale < 0.91f && gov.scaleIndex() == 1);

    for (int i = 0; i < 2; ++i) assert(!runWindow(gov, t, 90, 15, 10.2f).scaleChanged);
    r = runWindow(gov, t, 90, 15, 10.2f);
    assert(r.scaleChanged && r.scale > 0.81f && r.scale < 0.83f);
    for (int i = 0; i < 2; ++i) assert(!runWindow(gov, t, 90, 15, 10.2f).scaleChanged);
    r = runWindow(gov, t, 90, 15, 10.2f);
    assert(r.scaleChanged && r.scale > 0.77f && r.scale < 0.79f);
    for (int i = 0; i < 3; ++i) assert(!runWindow(gov, t, 90, 15, 10.2f).scaleChanged);
    assert(gov.scaleIndex() == 3);

    for (int w = 0; w < 14; ++w) {
      r = runWindow(gov, t, 90, 0);
      assert(!r.scaleChanged && r.action == PerfGovernor::Action::kNone && gov.boosted());
    }
    r = runWindow(gov, t, 90, 0);
    assert(r.scaleChanged && gov.scaleIndex() == 2 && gov.boosted() && r.action == PerfGovernor::Action::kNone);

    r = runWindow(gov, t, 90, 15, 10.2f);
    assert(r.scaleOscillated && gov.requiredScaleUpWindows() == 25);
  }

  // 8. forceScale overrides currentScale() immediately, even when adaptive/canAdjust is false.
  {
    PerfGovernor gov;
    PerfConfig cfg;
    cfg.adaptive = false;
    cfg.dynamicScale.enabled = true;
    cfg.dynamicScale.forceScale = 0.80f;
    gov.setConfig(cfg);
    gov.resetSession();
    assert(gov.currentScale() > 0.79f && gov.currentScale() < 0.81f);
    auto r = gov.onFrame(100000000, kPeriodNs, true, false);
    assert(r.scale > 0.79f && r.scale < 0.81f);
  }

  // 9. Hardware XR_META_performance_metrics GPU gating: pure CPU/JS spikes never drop dynamic scale.
  {
    PerfGovernor gov;
    PerfConfig cfg;
    cfg.dynamicScale.enabled = true;
    cfg.dynamicScale.steps = {1.0f, 0.90f, 0.82f, 0.78f};
    cfg.dynamicScale.downWindows = 3;
    cfg.dynamicScale.upWindows = 5;
    cfg.dynamicScale.gpuBudgetRatio = 0.85f;
    cfg.dynamicScale.gpuRecoverRatio = 0.70f;
    gov.setConfig(cfg);
    gov.resetSession();
    int64_t t = 100000000;
    auto runHwWindow = [&](int frames, int misses, float gpuMs, float cpuMs) {
      PerfGovernor::StepResult last;
      for (int i = 0; i < frames; ++i) {
        t += (i < misses) ? (kPeriodNs * 2) : kPeriodNs;
        last = gov.onFrame(t, kPeriodNs, true, true, gpuMs, cpuMs);
      }
      return last;
    };
    auto r = runHwWindow(90, 20, 5.0f, 14.0f);
    assert(r.action == PerfGovernor::Action::kBoost && r.hasHwGpu && !r.gpuSaturated && gov.currentScale() == 1.0f);
    for (int w = 0; w < 6; ++w) {
      r = runHwWindow(90, 20, 5.5f, 15.0f);
      assert(r.hasHwGpu && !r.gpuSaturated && !r.scaleChanged && gov.currentScale() == 1.0f);
    }
    assert(!runHwWindow(90, 6, 10.2f, 6.0f).scaleChanged);
    assert(!runHwWindow(90, 6, 10.2f, 6.0f).scaleChanged);
    r = runHwWindow(90, 6, 10.2f, 6.0f);
    assert(r.hasHwGpu && r.gpuSaturated && r.scaleChanged && r.scale > 0.89f && r.scale < 0.91f && gov.scaleIndex() == 1);
    for (int w = 0; w < 6; ++w) {
      r = runHwWindow(90, 0, 8.5f, 5.0f);
      assert(!r.scaleChanged && gov.scaleIndex() == 1);
    }
    for (int w = 0; w < 4; ++w) assert(!runHwWindow(90, 0, 6.5f, 5.0f).scaleChanged);
    r = runHwWindow(90, 0, 6.5f, 5.0f);
    assert(r.scaleChanged && gov.scaleIndex() == 0 && gov.currentScale() == 1.0f);
  }

  // 10. XR_FB_composition_layer_settings sharpening policy (off / scaled / always + extension fallback).
  {
    assert(host::parseSharpenMode("off") == host::SharpenMode::kOff);
    assert(host::parseSharpenMode("scaled") == host::SharpenMode::kScaled);
    assert(host::parseSharpenMode("always") == host::SharpenMode::kAlways);
    assert(host::parseSharpenMode("auto") == host::SharpenMode::kScaled);
    assert(host::parseSharpenMode("on") == host::SharpenMode::kAlways);
    assert(host::parseSharpenMode("unknown") == host::SharpenMode::kOff);
    assert(host::parseSharpenMode("") == host::SharpenMode::kOff);
    assert(std::string(host::sharpenModeName(host::SharpenMode::kOff)) == "off");
    assert(std::string(host::sharpenModeName(host::SharpenMode::kScaled)) == "scaled");
    assert(std::string(host::sharpenModeName(host::SharpenMode::kAlways)) == "always");

    assert(!host::shouldApplySharpening(host::SharpenMode::kOff, false, 0.80f));
    assert(!host::shouldApplySharpening(host::SharpenMode::kScaled, false, 0.80f));
    assert(!host::shouldApplySharpening(host::SharpenMode::kAlways, false, 1.00f));

    assert(!host::shouldApplySharpening(host::SharpenMode::kOff, true, 0.80f));
    assert(!host::shouldApplySharpening(host::SharpenMode::kScaled, true, 1.00f));
    assert(host::shouldApplySharpening(host::SharpenMode::kScaled, true, 0.90f));
    assert(host::shouldApplySharpening(host::SharpenMode::kScaled, true, 0.80f));
    assert(host::shouldApplySharpening(host::SharpenMode::kAlways, true, 1.00f));
    assert(host::shouldApplySharpening(host::SharpenMode::kAlways, true, 0.80f));
  }

  // 11. Boot sentinel rejection: out-of-range OpenXR perf metrics (> 200 ms frametime or > 100% util) are ignored.
  {
    assert(host::isValidPerfMetricMs(0.0f));
    assert(host::isValidPerfMetricMs(11.11f));
    assert(host::isValidPerfMetricMs(200.0f));
    assert(!host::isValidPerfMetricMs(200.01f));
    assert(!host::isValidPerfMetricMs(248128.91f));
    assert(!host::isValidPerfMetricMs(-1.0f));
    assert(!host::isValidPerfMetricMs(std::numeric_limits<float>::quiet_NaN()));
    assert(!host::isValidPerfMetricMs(std::numeric_limits<float>::infinity()));

    assert(host::isValidPerfMetricUtilPct(0.0f));
    assert(host::isValidPerfMetricUtilPct(58.5f));
    assert(host::isValidPerfMetricUtilPct(100.0f));
    assert(!host::isValidPerfMetricUtilPct(100.01f));
    assert(!host::isValidPerfMetricUtilPct(250.0f));
    assert(!host::isValidPerfMetricUtilPct(-0.1f));

    PerfGovernor gov;
    PerfConfig cfg;
    cfg.dynamicScale.enabled = true;
    cfg.dynamicScale.steps = {1.0f, 0.90f, 0.82f, 0.78f};
    cfg.dynamicScale.downWindows = 1;
    cfg.dynamicScale.upWindows = 5;
    cfg.dynamicScale.gpuBudgetRatio = 0.85f;
    cfg.dynamicScale.gpuRecoverRatio = 0.70f;
    gov.setConfig(cfg);
    gov.resetSession();
    int64_t t = 100000000;
    for (int i = 0; i < 90; ++i) {
      t += (i < 10) ? (kPeriodNs * 2) : kPeriodNs;
      gov.onFrame(t, kPeriodNs, true, true, 5.0f, 14.0f);
    }
    assert(gov.boosted() && gov.scaleIndex() == 0);
    PerfGovernor::StepResult r;
    for (int i = 0; i < 90; ++i) {
      t += (i < 30) ? (kPeriodNs * 2) : kPeriodNs;
      const float gpu = (i < 18) ? 248128.91f : 6.0f;
      r = gov.onFrame(t, kPeriodNs, true, true, gpu, 27.63f);
    }
    assert(r.hasHwGpu && r.avgAppGpuMs > 5.9f && r.avgAppGpuMs < 6.1f && !r.gpuSaturated);
    assert(!r.scaleChanged && gov.scaleIndex() == 0 && gov.currentScale() == 1.0f);

    for (int i = 0; i < 90; ++i) {
      t += (i < 10) ? (kPeriodNs * 2) : kPeriodNs;
      r = gov.onFrame(t, kPeriodNs, true, true, 248128.91f, 248128.91f);
    }
    assert(!r.hasHwGpu && !r.gpuSaturated && r.avgAppGpuMs < 0.0f && r.avgAppCpuMs < 0.0f);
    assert(!r.scaleChanged && gov.scaleIndex() == 0);
  }

  // 12. CPU-bound scale recovery: recovers to 1.0x when GPU headroom is clean while holding BOOST clocks.
  {
    constexpr int64_t kPeriod72Ns = 13888889;  // 72 Hz (13.89 ms budget; 0.85x=11.81 ms, 0.70x=9.72 ms)
    PerfGovernor gov;
    PerfConfig cfg;
    cfg.dynamicScale.enabled = true;
    cfg.dynamicScale.steps = {1.0f, 0.90f, 0.82f, 0.78f};
    cfg.dynamicScale.downWindows = 2;
    cfg.dynamicScale.upWindows = 5;
    cfg.dynamicScale.backoffStep = 10;
    cfg.dynamicScale.maxUpWindows = 45;
    cfg.dynamicScale.gpuBudgetRatio = 0.85f;
    cfg.dynamicScale.gpuRecoverRatio = 0.70f;
    gov.setConfig(cfg);
    gov.resetSession();
    int64_t t = 100000000;
    auto run72Window = [&](int misses, float gpuMs, float cpuMs) {
      PerfGovernor::StepResult last;
      for (int i = 0; i < 90; ++i) {
        t += (i < misses) ? (kPeriod72Ns * 2) : kPeriod72Ns;
        last = gov.onFrame(t, kPeriod72Ns, true, true, gpuMs, cpuMs);
      }
      return last;
    };
    auto r = run72Window(10, 12.2f, 8.0f);
    assert(r.action == PerfGovernor::Action::kBoost && gov.scaleIndex() == 0);
    assert(!run72Window(10, 12.2f, 8.0f).scaleChanged);
    r = run72Window(10, 12.2f, 8.0f);
    assert(r.scaleChanged && gov.scaleIndex() == 1 && r.scale > 0.89f && r.scale < 0.91f);

    for (int w = 0; w < 6; ++w) {
      r = run72Window(20, 10.5f, 17.5f);
      assert(!r.scaleChanged && gov.scaleIndex() == 1 && gov.boosted());
    }
    for (int w = 0; w < 4; ++w) {
      r = run72Window(20, 8.6f, 17.5f);
      assert(!r.scaleChanged && gov.scaleIndex() == 1 && gov.boosted());
    }
    r = run72Window(20, 8.6f, 17.5f);
    assert(r.scaleChanged && gov.scaleIndex() == 0 && gov.currentScale() == 1.0f && gov.boosted());
  }

  // 13. Genuinely GPU-bound session holds scaled resolution and keeps oscillation backoff.
  {
    constexpr int64_t kPeriod72Ns = 13888889;
    PerfGovernor gov;
    PerfConfig cfg;
    cfg.dynamicScale.enabled = true;
    cfg.dynamicScale.steps = {1.0f, 0.90f, 0.82f, 0.78f};
    cfg.dynamicScale.downWindows = 2;
    cfg.dynamicScale.upWindows = 5;
    cfg.dynamicScale.backoffStep = 10;
    cfg.dynamicScale.maxUpWindows = 45;
    cfg.dynamicScale.gpuBudgetRatio = 0.85f;
    cfg.dynamicScale.gpuRecoverRatio = 0.70f;
    gov.setConfig(cfg);
    gov.resetSession();
    int64_t t = 100000000;
    auto run72Window = [&](int misses, float gpuMs, float cpuMs) {
      PerfGovernor::StepResult last;
      for (int i = 0; i < 90; ++i) {
        t += (i < misses) ? (kPeriod72Ns * 2) : kPeriod72Ns;
        last = gov.onFrame(t, kPeriod72Ns, true, true, gpuMs, cpuMs);
      }
      return last;
    };
    assert(run72Window(10, 12.2f, 7.0f).action == PerfGovernor::Action::kBoost);
    assert(!run72Window(10, 12.2f, 7.0f).scaleChanged);
    auto r = run72Window(10, 12.2f, 7.0f);
    assert(r.scaleChanged && r.gpuSaturated && gov.scaleIndex() == 1);
    for (int w = 0; w < 10; ++w) {
      r = run72Window(0, 10.5f, 7.0f);
      assert(!r.scaleChanged && gov.scaleIndex() == 1 && gov.boosted());
    }
    for (int w = 0; w < 4; ++w) assert(!run72Window(0, 8.0f, 7.0f).scaleChanged);
    r = run72Window(0, 8.0f, 7.0f);
    assert(r.scaleChanged && gov.scaleIndex() == 0);
    r = run72Window(10, 12.2f, 7.0f);
    assert(r.gpuSaturated && r.scaleOscillated && gov.requiredScaleUpWindows() == 15);
  }

  // 14. The hold is bounded. A game at a steady 90 fps with 9.5 ms of GPU time (over 85% of the frame) takes one bad
  // window. With the stable ratio and the GPU gate asked for, no window after it counts as stable; BOOST is given up
  // all the same, maxBoostWindows after that bad window, and stays off while nothing is missed.
  {
    PerfGovernor gov;
    PerfConfig cfg = tuned();
    cfg.metrics = true; cfg.gpuGate = true;
    assert(cfg.maxBoostWindows == 60);
    gov.setConfig(cfg);
    gov.resetSession();
    int64_t t = 100000000;
    assert(runWindow(gov, t, 90, 0, 9.5f).action == PerfGovernor::Action::kNone);
    assert(runWindow(gov, t, 90, 30, 9.5f).action == PerfGovernor::Action::kBoost);
    for (int w = 0; w < 59; ++w) {
      auto r = runWindow(gov, t, 90, 0, 9.5f);
      assert(r.gpuSaturated && r.action == PerfGovernor::Action::kNone && gov.boosted());
    }
    auto r = runWindow(gov, t, 90, 0, 9.5f);
    assert(r.action == PerfGovernor::Action::kStepDown && r.heldOut && r.heldWindows == 60 && !gov.boosted());
    assert(gov.desiredLevel(0, host::kPerfLevelBoost) == host::kPerfLevelSustainedHigh && gov.desiredLevel(1, host::kPerfLevelBoost) == host::kPerfLevelSustainedHigh);
    for (int w = 0; w < 200; ++w) assert(runWindow(gov, t, 90, 0, 9.5f).action == PerfGovernor::Action::kNone && !gov.boosted());
    // the same with windows that are merely stressed (2 or 3 misses in 90: over the stable ratio, under the boost one)
    assert(runWindow(gov, t, 90, 30, 5.0f).action == PerfGovernor::Action::kBoost);
    int held = 0;
    while (runWindow(gov, t, 90, 2 + (held & 1), 5.0f).action == PerfGovernor::Action::kNone) { ++held; assert(held < 1000); }
    assert(!gov.boosted() && held == gov.config().maxBoostWindows - 1);
    // with headroom, the gate lets go after the stable windows asked for
    assert(runWindow(gov, t, 90, 30, 5.0f).action == PerfGovernor::Action::kBoost);
    held = 0;
    while (runWindow(gov, t, 90, 0, 5.0f).action == PerfGovernor::Action::kNone) { ++held; assert(held < 1000); }
    assert(!gov.boosted() && held == gov.requiredStableWindows() - 1);
  }

  // 15. A scale left reduced does not pin BOOST either: BOOST goes at the bound, and the scale still climbs back,
  // notch by notch, once the GPU has headroom, without BOOST.
  {
    PerfGovernor gov;
    PerfConfig cfg;
    cfg.metrics = true;
    cfg.dynamicScale.enabled = true;
    cfg.dynamicScale.downWindows = 1;
    cfg.dynamicScale.upWindows = 5;
    gov.setConfig(cfg);
    gov.resetSession();
    int64_t t = 100000000;
    assert(runWindow(gov, t, 90, 20, 11.0f).action == PerfGovernor::Action::kBoost);
    assert(runWindow(gov, t, 90, 20, 11.0f).scaleChanged && gov.scaleIndex() == 1);
    assert(runWindow(gov, t, 90, 20, 10.5f).scaleChanged && gov.scaleIndex() == 2);
    // 8.5 ms at the reduced scale: neither saturated nor under the recover ratio (7.8 ms). Holds for 60 windows.
    for (int w = 0; w < 59; ++w) { auto r = runWindow(gov, t, 90, 0, 8.5f); assert(r.action == PerfGovernor::Action::kNone && !r.scaleChanged && gov.boosted()); }
    auto r = runWindow(gov, t, 90, 0, 8.5f);
    assert(r.action == PerfGovernor::Action::kStepDown && r.heldOut && !gov.boosted() && gov.scaleIndex() == 2);
    for (int w = 0; w < 100; ++w) assert(!runWindow(gov, t, 90, 0, 8.5f).scaleChanged && !gov.boosted());
    for (int w = 0; w < 4; ++w) assert(!runWindow(gov, t, 90, 0, 6.0f).scaleChanged);
    assert(runWindow(gov, t, 90, 0, 6.0f).scaleChanged && gov.scaleIndex() == 1 && !gov.boosted());
    for (int w = 0; w < 4; ++w) assert(!runWindow(gov, t, 90, 0, 6.0f).scaleChanged);
    assert(runWindow(gov, t, 90, 0, 6.0f).scaleChanged && gov.scaleIndex() == 0 && gov.currentScale() == 1.0f);
  }

  // 16. No metrics to go by (the extension absent, or xr.perf off): the scale is not allowed to move, and says 1.
  {
    PerfGovernor gov;
    PerfConfig cfg;
    cfg.dynamicScale.enabled = true;
    cfg.dynamicScale.downWindows = 1;
    gov.setConfig(cfg);
    gov.setScaleAllowed(false);
    gov.resetSession();
    int64_t t = 100000000;
    for (int w = 0; w < 10; ++w) assert(!runWindow(gov, t, 90, 20, 11.0f).scaleChanged);
    assert(gov.currentScale() == 1.0f && gov.boosted());
    // forced (debug.webxr.scale) it is fixed regardless
    cfg.dynamicScale.forceScale = 0.8f;
    gov.setConfig(cfg);
    assert(gov.currentScale() > 0.79f && gov.currentScale() < 0.81f);
  }

  std::puts("perf_governor_test: ok");
  return 0;
}
