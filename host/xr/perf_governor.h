#pragma once
// XR_EXT_performance_settings adaptive governor with hysteresis, oscillation backoff,
// GLES-safe OpenXR subImage.imageRect dynamic viewport scaling, XR_META_performance_metrics
// hardware GPU/CPU gating (with sentinel clamping), and XR_FB_composition_layer_settings sharpening policy.
// Pure C++ (no OpenXR headers) so host/tests/perf_governor_test.cpp runs directly on any host.
//
// A default PerfConfig is the governor the host always had: BOOST over a window with missRatio of its frames
// missed, back after stableWindows (5) windows under that ratio. Everything else here is asked for in host.json
// (xr.perf.*, README): the stricter stable ratio, the backoff, the GPU gate, the metrics and the dynamic scale.
// Whatever holds BOOST (stressed windows, a saturated GPU, a reduced scale), it is given up maxBoostWindows after
// the last bad window: a game that settles just under its budget does not run hot for the rest of the session.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace host {

// Matches XrPerfSettingsLevelEXT numeric values in openxr.h.
constexpr int kPerfLevelPowerSavings = 0;
constexpr int kPerfLevelSustainedLow = 25;
constexpr int kPerfLevelSustainedHigh = 50;
constexpr int kPerfLevelBoost = 75;

// Upper bounds for plausible XR_META_performance_metrics samples.
// Meta OpenXR can emit bogus boot-frame sentinels (e.g. 248,128.91 ms for app/gpu_frametime);
// rejecting out-of-range values before aggregation keeps PerfGovernor, perfLine(), and __hostXrPerf clean.
constexpr float kMaxPerfMetricFrameMs = 200.0f;
constexpr float kMaxPerfMetricUtilPct = 100.0f;

inline bool isValidPerfMetricMs(float v) {
  return std::isfinite(v) && v >= 0.0f && v <= kMaxPerfMetricFrameMs;
}

inline bool isValidPerfMetricUtilPct(float v) {
  return std::isfinite(v) && v >= 0.0f && v <= kMaxPerfMetricUtilPct;
}

// Rounds a scaled eye extent to a multiple of align (8 or 16 px for Adreno GMEM tile alignment).
// At scale >= 0.999 returns exact full extent with zero rounding drift.
inline int alignScaledExtent(int full, float scale, int align = 16) {
  if (full <= 0) return 0;
  if (scale >= 0.999f) return full;
  if (scale < 0.5f) scale = 0.5f;
  if (align < 1) align = 1;
  const int raw = (int)(full * scale + 0.5f);
  int aligned = ((raw + align / 2) / align) * align;
  if (aligned < align) aligned = std::min(align, full);
  if (aligned > full) aligned = full;
  return aligned;
}

enum class SharpenMode { kOff, kScaled, kAlways };

// "off" | "scaled" (only while the dynamic scale is under 1; "auto" is the same) | "always" ("on"). Anything else: off.
inline SharpenMode parseSharpenMode(const std::string& s) {
  if (s == "always" || s == "on" || s == "1") return SharpenMode::kAlways;
  if (s == "scaled" || s == "auto") return SharpenMode::kScaled;
  return SharpenMode::kOff;
}

inline const char* sharpenModeName(SharpenMode m) {
  switch (m) {
    case SharpenMode::kOff: return "off";
    case SharpenMode::kAlways: return "always";
    case SharpenMode::kScaled: default: return "scaled";
  }
}

inline bool shouldApplySharpening(SharpenMode mode, bool extAvailable, float currentScale) {
  if (!extAvailable || mode == SharpenMode::kOff) return false;
  if (mode == SharpenMode::kAlways) return true;
  return currentScale < 0.999f;
}

struct DynamicScaleConfig {
  bool enabled = false;                                    // opt-in via host.json xr.perf.dynamicScale.enabled
  std::vector<float> steps = {1.0f, 0.90f, 0.82f, 0.78f};  // descending scale ladder, index 0 = 1.0
  int downWindows = 3;                                     // consecutive bad windows while already at BOOST GPU
  int upWindows = 15;                                      // consecutive clean windows before stepping back up
  int backoffStep = 10;                                    // extra clean windows added on scale-up oscillation
  int maxUpWindows = 45;                                   // upward dwell cap after repeated oscillations
  int align = 16;                                          // pixel tile alignment (Adreno GMEM)
  bool centered = false;                                   // the scaled rect in the middle of the eye's image instead of its lower left corner
  float forceScale = 1.0f;                                 // debug override (< 1.0 forces fixed scale)
  float gpuBudgetRatio = 0.85f;                            // XR_META_performance_metrics app_gpu_time / frameBudget threshold confirming GPU saturation
  float gpuRecoverRatio = 0.70f;                           // app_gpu_time / frameBudget ceiling required to step scale back up
  SharpenMode sharpen = SharpenMode::kOff;                 // XR_FB_composition_layer_settings QUALITY_SHARPENING mode ("off"|"scaled"|"always")
};

struct PerfConfig {
  bool enabled = true;            // set levels at all (false: leave the runtime's defaults)
  bool adaptive = true;           // escalate to BOOST over a bad window, drop back after sustained clean windows
  int startLevel = kPerfLevelSustainedHigh;
  int window = 90;                // frames per evaluation window (~1 s at 90 Hz)
  float missRatio = 0.05f;        // window is bad when missed frames >= max(1, floor(ratio * window))
  float stableMissRatio = -1.0f;  // while boosted, a window is stable with misses <= floor(ratio * window); < 0: every window that is not bad
  int stableWindows = 5;          // consecutive stable windows (~5 s at 90 Hz) before stepping down from BOOST
  int backoffStep = 0;            // extra stable windows asked when a downshift re-boosts within relockWindows (0: none)
  int maxStableWindows = 60;      // dwell cap after repeated oscillations (~60 s at 90 Hz)
  int relockWindows = 3;          // re-boosting within this many windows of a downshift counts as oscillation
  int maxBoostWindows = 60;       // BOOST is given up this many windows after the last bad one, whatever else holds it
  bool boostGpu = true;           // whether BOOST also raises GPU (false: CPU-only boost)
  bool metrics = false;           // read XR_META_performance_metrics each frame (app GPU/CPU frame time, GPU utilisation)
  bool gpuGate = false;           // a window with the app's GPU time over dynamicScale.gpuBudgetRatio is not stable (needs metrics)
  DynamicScaleConfig dynamicScale;
};

class PerfGovernor {
 public:
  enum class Action { kNone, kBoost, kStepDown };

  struct StepResult {
    Action action = Action::kNone;
    int misses = 0;
    int frames = 0;
    int stableCount = 0;
    int nextRequiredStable = 0;
    bool oscillated = false;
    bool heldOut = false;        // kStepDown because maxBoostWindows passed since the last bad window, not on stable windows
    int heldWindows = 0;
    bool scaleChanged = false;
    float scale = 1.0f;
    bool scaleOscillated = false;
    bool hasHwGpu = false;
    float avgAppGpuMs = -1.0f;
    float avgAppCpuMs = -1.0f;
    bool gpuSaturated = false;
  };

  void setConfig(const PerfConfig& c) {
    cfg_ = c;
    if (cfg_.window < 10) cfg_.window = 10;
    if (cfg_.stableWindows < 1) cfg_.stableWindows = 1;
    if (cfg_.backoffStep < 0) cfg_.backoffStep = 0;
    if (cfg_.maxStableWindows < cfg_.stableWindows) cfg_.maxStableWindows = cfg_.stableWindows;
    if (cfg_.maxBoostWindows < cfg_.maxStableWindows) cfg_.maxBoostWindows = cfg_.maxStableWindows;
    if (cfg_.relockWindows < 0) cfg_.relockWindows = 0;
    requiredStable_ = std::clamp(requiredStable_, cfg_.stableWindows, cfg_.maxStableWindows);

    // Sanitize dynamicScale config.
    auto& ds = cfg_.dynamicScale;
    if (ds.downWindows < 1) ds.downWindows = 1;
    if (ds.upWindows < 1) ds.upWindows = 1;
    if (ds.backoffStep < 0) ds.backoffStep = 0;
    if (ds.maxUpWindows < ds.upWindows) ds.maxUpWindows = ds.upWindows;
    if (ds.align < 1) ds.align = 1;
    ds.forceScale = std::clamp(ds.forceScale, 0.5f, 1.0f);
    ds.gpuBudgetRatio = std::clamp(ds.gpuBudgetRatio, 0.50f, 1.20f);
    ds.gpuRecoverRatio = std::clamp(ds.gpuRecoverRatio, 0.30f, ds.gpuBudgetRatio);
    std::vector<float> clean;
    clean.push_back(1.0f);
    for (float s : ds.steps) {
      if (!(s >= 0.5f && s < 0.999f)) continue;
      clean.push_back(s);
    }
    std::sort(clean.begin() + 1, clean.end(), [](float a, float b) { return a > b; });
    std::vector<float> dedup;
    for (float s : clean) {
      if (dedup.empty() || dedup.back() - s > 0.005f) dedup.push_back(s);
    }
    ds.steps = std::move(dedup);
    if (scaleIdx_ >= (int)ds.steps.size()) scaleIdx_ = (int)ds.steps.size() - 1;
    requiredScaleUp_ = std::clamp(requiredScaleUp_, ds.upWindows, ds.maxUpWindows);
  }

  const PerfConfig& config() const { return cfg_; }

  // The dynamic scale can only ever move with hardware GPU timing behind it: `on` once the metrics are being read.
  void setScaleAllowed(bool on) { scaleAllowed_ = on; if (!on) scaleIdx_ = 0; }
  bool scaleAllowed() const { return scaleAllowed_; }

  void resetSession() {
    lastPredicted_ = 0;
    winFrames_ = 0;
    winMisses_ = 0;
    stable_ = 0;
    boost_ = false;
    sinceBad_ = 0;
    requiredStable_ = cfg_.stableWindows;
    sinceDownshift_ = -1;
    shClean_ = 0;
    scaleIdx_ = 0;
    scaleBadStreak_ = 0;
    scaleCleanStreak_ = 0;
    requiredScaleUp_ = cfg_.dynamicScale.upWindows;
    sinceScaleUp_ = -1;
    scaleFullClean_ = 0;
    winGpuSumMs_ = 0.0;
    winGpuCount_ = 0;
    winCpuSumMs_ = 0.0;
    winCpuCount_ = 0;
    winPeriodNs_ = 0;
  }

  // Per frame, no allocation: a frame whose predicted display time moved by more than 1.5 periods missed at least one
  // vsync. Over each window: bad (misses >= missRatio) -> BOOST; requiredStable stable windows in a row -> back to
  // startLevel. With stableMissRatio set, the windows between it and missRatio reset the streak instead of counting,
  // and with backoffStep a re-boost within relockWindows of a downshift extends the next dwell, up to
  // maxStableWindows. BOOST never outlives maxBoostWindows windows without a bad one.
  // The dynamic scale (enabled, allowed and not forced) steps down only on hardware evidence: downWindows bad windows
  // in a row while ALREADY at BOOST with the app's GPU time at gpuBudgetRatio of the frame; missed frames alone (a
  // CPU-bound page) never lower it. It steps back up after requiredScaleUp windows with the GPU time under
  // gpuRecoverRatio, one notch at a time, boosted or not.
  StepResult onFrame(int64_t predicted, int64_t period, bool sessionActive, bool canAdjust,
                     float appGpuTimeMs = -1.0f, float appCpuTimeMs = -1.0f) {
    StepResult out;
    out.scale = currentScale();
    if (!sessionActive) { lastPredicted_ = 0; return out; }
    if (lastPredicted_ != 0 && period > 0 && predicted - lastPredicted_ > period + period / 2) {
      winMisses_++;
      missesStat_++;
    }
    lastPredicted_ = predicted;
    if (!cfg_.enabled || !cfg_.adaptive || !canAdjust) return out;
    if (period > 0) winPeriodNs_ = period;
    if (isValidPerfMetricMs(appGpuTimeMs)) { winGpuSumMs_ += appGpuTimeMs; winGpuCount_++; }
    if (isValidPerfMetricMs(appCpuTimeMs)) { winCpuSumMs_ += appCpuTimeMs; winCpuCount_++; }
    if (++winFrames_ < cfg_.window) return out;

    const int boostThreshold = std::max(1, (int)(cfg_.missRatio * cfg_.window));
    const int stableMax = cfg_.stableMissRatio < 0.0f ? boostThreshold - 1 : std::min(boostThreshold - 1, (int)(cfg_.stableMissRatio * cfg_.window));
    const auto& ds = cfg_.dynamicScale;
    const bool dynActive = ds.enabled && scaleAllowed_ && ds.forceScale >= 0.999f && ds.steps.size() > 1;
    const float budgetMs = winPeriodNs_ > 0 ? (float)((double)winPeriodNs_ / 1e6) : (1000.0f / 72.0f);
    const bool hasHwGpu = winGpuCount_ > 0;
    const float avgGpuMs = hasHwGpu ? (float)(winGpuSumMs_ / (double)winGpuCount_) : -1.0f;
    const float avgCpuMs = winCpuCount_ > 0 ? (float)(winCpuSumMs_ / (double)winCpuCount_) : -1.0f;
    const bool gpuSaturated = hasHwGpu && avgGpuMs >= budgetMs * ds.gpuBudgetRatio;
    const bool gpuHeadroomClean = !hasHwGpu || avgGpuMs <= budgetMs * ds.gpuRecoverRatio;
    out.misses = winMisses_;
    out.frames = winFrames_;
    out.hasHwGpu = hasHwGpu;
    out.avgAppGpuMs = avgGpuMs;
    out.avgAppCpuMs = avgCpuMs;
    out.gpuSaturated = gpuSaturated;

    if (winMisses_ >= boostThreshold) {
      const bool wasBoosted = boost_;
      stable_ = 0;
      shClean_ = 0;
      sinceBad_ = 0;
      if (!boost_) {
        if (sinceDownshift_ >= 0 && sinceDownshift_ < cfg_.relockWindows && cfg_.backoffStep > 0) {
          requiredStable_ = std::min(cfg_.maxStableWindows, requiredStable_ + cfg_.backoffStep);
          out.oscillated = true;
        }
        boost_ = true;
        sinceDownshift_ = -1;
        out.action = Action::kBoost;
      }
      if (dynActive) {
        scaleFullClean_ = 0;
        // Resolution steps down only when the GPU time is measured near or above the frame budget: never on missed
        // frames alone (a CPU, JS or GC spike, or a page that is CPU-bound all along).
        const bool wantScaleDown = wasBoosted && cfg_.boostGpu && gpuSaturated;
        if (wantScaleDown) {
          scaleCleanStreak_ = 0;
          if (sinceScaleUp_ >= 0 && sinceScaleUp_ < cfg_.relockWindows && ds.backoffStep > 0) {
            requiredScaleUp_ = std::min(ds.maxUpWindows, requiredScaleUp_ + ds.backoffStep);
            out.scaleOscillated = true;
            sinceScaleUp_ = -1;
          }
          if (++scaleBadStreak_ >= ds.downWindows) {
            if (scaleIdx_ + 1 < (int)ds.steps.size()) {
              scaleIdx_++;
              out.scaleChanged = true;
            }
            scaleBadStreak_ = 0;
          }
        } else {
          scaleBadStreak_ = 0;
          if (sinceScaleUp_ >= 0) sinceScaleUp_++;
          // Even while CPU-bound (missed frames >= boostThreshold), if hardware GPU timing proves clear
          // GPU headroom, recover dynamic resolution back toward 1.0x while holding BOOST clocks.
          if (scaleIdx_ > 0 && hasHwGpu && gpuHeadroomClean) scaleCleanWindow(out);
          else scaleCleanStreak_ = 0;
        }
      }
    } else if (boost_) {
      bool release = false;
      sinceBad_++;
      scaleBadStreak_ = 0;
      if (sinceScaleUp_ >= 0) sinceScaleUp_++;
      if (dynActive && scaleIdx_ > 0) {
        // Hold BOOST clock while resolution is scaled down; recover scale back to 1.0x first once GPU has headroom.
        stable_ = 0;
        if (hasHwGpu ? gpuHeadroomClean : (winMisses_ <= stableMax)) scaleCleanWindow(out);
        else scaleCleanStreak_ = 0;
      } else if (winMisses_ <= stableMax && !(cfg_.gpuGate && gpuSaturated)) {
        if (dynActive && requiredScaleUp_ > ds.upWindows && ++scaleFullClean_ >= requiredScaleUp_) {
          requiredScaleUp_ = std::max(ds.upWindows, requiredScaleUp_ - ds.backoffStep);
          scaleFullClean_ = 0;
        }
        if (++stable_ >= requiredStable_) { release = true; out.stableCount = stable_; }
      } else {
        // Stressed window (stableMax < misses < boostThreshold or GPU still saturated): remain boosted.
        stable_ = 0;
        scaleFullClean_ = 0;
      }
      // The bound on all of the above: this long without a bad window and BOOST goes, at whatever scale.
      if (!release && sinceBad_ >= std::max(cfg_.maxBoostWindows, requiredStable_)) { release = true; out.heldOut = true; out.heldWindows = sinceBad_; }
      if (release) {
        out.action = Action::kStepDown;
        boost_ = false;
        stable_ = 0;
        sinceDownshift_ = 0;
        shClean_ = 0;
      }
    } else {
      scaleBadStreak_ = 0;
      if (sinceDownshift_ >= 0) sinceDownshift_++;
      if (sinceScaleUp_ >= 0) sinceScaleUp_++;
      // A scale left reduced when BOOST was given up still recovers once the GPU has headroom.
      if (dynActive && scaleIdx_ > 0 && winMisses_ <= stableMax && gpuHeadroomClean) scaleCleanWindow(out);
      else scaleCleanStreak_ = 0;
      if (winMisses_ <= stableMax) {
        if (requiredStable_ > cfg_.stableWindows && ++shClean_ >= requiredStable_) {
          requiredStable_ = std::max(cfg_.stableWindows, requiredStable_ - cfg_.backoffStep);
          shClean_ = 0;
        }
        if (dynActive && requiredScaleUp_ > ds.upWindows && ++scaleFullClean_ >= requiredScaleUp_) {
          requiredScaleUp_ = std::max(ds.upWindows, requiredScaleUp_ - ds.backoffStep);
          scaleFullClean_ = 0;
        }
      } else {
        shClean_ = 0;
        scaleFullClean_ = 0;
      }
    }

    out.nextRequiredStable = requiredStable_;
    out.scale = currentScale();
    winFrames_ = 0;
    winMisses_ = 0;
    winGpuSumMs_ = 0.0;
    winGpuCount_ = 0;
    winCpuSumMs_ = 0.0;
    winCpuCount_ = 0;
    return out;
  }

  // domain: 0 = CPU, 1 = GPU
  int desiredLevel(int domain, int thermalCap) const {
    const bool wantBoost = boost_ && (domain == 0 || cfg_.boostGpu);
    int want = wantBoost ? kPerfLevelBoost : cfg_.startLevel;
    if (want > thermalCap) want = thermalCap;
    return want;
  }

  float currentScale() const {
    if (cfg_.dynamicScale.forceScale < 0.999f) return cfg_.dynamicScale.forceScale;
    if (!cfg_.dynamicScale.enabled || !scaleAllowed_ || cfg_.dynamicScale.steps.empty()) return 1.0f;
    return cfg_.dynamicScale.steps[scaleIdx_];
  }

  int scaleIndex() const { return scaleIdx_; }
  int requiredScaleUpWindows() const { return requiredScaleUp_; }
  bool boosted() const { return boost_; }
  int requiredStableWindows() const { return requiredStable_; }
  int takeMissesStat() { int m = missesStat_; missesStat_ = 0; return m; }

 private:
  // One more window with GPU headroom at a reduced scale: a notch back up after requiredScaleUp_ of them in a row.
  void scaleCleanWindow(StepResult& out) {
    if (++scaleCleanStreak_ < requiredScaleUp_) return;
    scaleIdx_--;
    scaleCleanStreak_ = 0;
    sinceScaleUp_ = 0;
    out.scaleChanged = true;
  }

  PerfConfig cfg_;
  bool boost_ = false;
  bool scaleAllowed_ = true;
  int winFrames_ = 0;
  int winMisses_ = 0;
  int stable_ = 0;
  int sinceBad_ = 0;
  int missesStat_ = 0;
  int requiredStable_ = 5;
  int sinceDownshift_ = -1;
  int shClean_ = 0;
  int scaleIdx_ = 0;
  int scaleBadStreak_ = 0;
  int scaleCleanStreak_ = 0;
  int requiredScaleUp_ = 15;
  int sinceScaleUp_ = -1;
  int scaleFullClean_ = 0;
  double winGpuSumMs_ = 0.0;
  int winGpuCount_ = 0;
  double winCpuSumMs_ = 0.0;
  int winCpuCount_ = 0;
  int64_t winPeriodNs_ = 0;
  int64_t lastPredicted_ = 0;
};

}  // namespace host
