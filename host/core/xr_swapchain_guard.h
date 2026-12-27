#pragma once
// OpenXR swapchain timeout, state-machine, and frame-dispatch safety helpers.
//
// 1. Bounded xrWaitSwapchainImage timeout (kSwapchainWaitNs = 2 s instead of XR_INFINITE_DURATION):
//    OpenXR defines XR_TIMEOUT_EXPIRED = 1 (> 0), so XR_SUCCEEDED(XR_TIMEOUT_EXPIRED) is TRUE.
//    swapchainWaitReady() requires exact XR_SUCCESS (0) so a timed-out swapchain image is never
//    treated as ready for rendering.
//
// 2. OpenXR 1.0/1.1 swapchain wait state machine (SwapchainWaitState + swapchainAcquireAndWait):
//    When xrWaitSwapchainImage returns XR_TIMEOUT_EXPIRED (+1), the acquired image is STILL acquired
//    and unwaited. Calling xrReleaseSwapchainImage before a successful wait returns
//    XR_ERROR_CALL_ORDER_INVALID and leaks the swapchain slot. Instead, retain pendingIndex and
//    retry xrWaitSwapchainImage on the next acquire without calling xrAcquireSwapchainImage again;
//    reset on destroySwapchain().
//
// 3. End-frame swapchain handle, serial, and view-count guards (canReleaseEndFrameSwapchain,
//    canSubmitEndFrameProjection):
//    If destroySwapchain() ran mid-frame (e.g. session.end() during a frame callback) or was
//    recreated (session.end() + session.start() mid-frame), endFrame() must not release or submit
//    XR_NULL_HANDLE or an unacquired new swapchain. Projection submission also requires >= 2 located
//    views so zero-quaternion poses are never submitted.
//
// This header takes no OpenXR types so its test builds without a runtime; xr/openxr_device.cpp and the test
// assert the two result codes it spells out against <openxr/openxr.h>.
//
// 4. Unacquired-frame dispatch guard (shouldDispatchXrFrame):
//    When shouldRender is true and a projection swapchain exists, yet acquire() failed or timed out
//    (colorTexture == 0), skip JS/GL rendering for that frame and still close xrBeginFrame with a
//    0-layer xrEndFrame so the engine does not draw into the previous frame's already-released
//    compositor-owned swapchain image.
#include <cstddef>
#include <cstdint>

namespace host {

// 2.0 s upper bound on xrWaitSwapchainImage (normal 72/90 Hz frames are 11-14 ms).
constexpr int64_t kSwapchainWaitNs = 2000000000LL;

// OpenXR XR_SUCCESS is 0; XR_TIMEOUT_EXPIRED is +1 (which XR_SUCCEEDED treats as true).
constexpr int kXrSuccess = 0;
constexpr int kXrTimeoutExpired = 1;
inline bool swapchainWaitReady(int xrResult) { return xrResult == kXrSuccess; }

// Guard OpenXrDevice::endFrame against a swapchain destroyed OR recreated mid-frame.
// When frameSwapchainSerial / currentSwapchainSerial are provided, also require the acquired image
// to belong to the current swapchain serial so a mid-frame recreate never releases an unacquired
// new swapchain.
inline bool canReleaseEndFrameSwapchain(uint32_t colorTexture, bool swapchainValid,
                                        uint32_t frameSwapchainSerial = 0,
                                        uint32_t currentSwapchainSerial = 0) {
  if (colorTexture == 0 || !swapchainValid) return false;
  if (frameSwapchainSerial != 0 || currentSwapchainSerial != 0) {
    return frameSwapchainSerial != 0 && frameSwapchainSerial == currentSwapchainSerial;
  }
  return true;
}

// Guard 2-view projection submission when xrLocateViews returned fewer than 2 views.
inline bool canSubmitEndFrameProjection(bool hasSwap, uint32_t viewCount) {
  return hasSwap && viewCount >= 2;
}

// OpenXR 1.0/1.1 swapchain acquire + wait state machine.
enum class SwapchainAcquireStatus : uint8_t { kReady, kAcquireFailed, kTimeout, kWaitError, kInvalidIndex };
struct SwapchainWaitState {
  bool pending = false;
  uint32_t pendingIndex = 0;
  void reset() { pending = false; pendingIndex = 0; }
};

template <class AcquireFn, class WaitFn, class ReleaseFn>
inline SwapchainAcquireStatus swapchainAcquireAndWait(SwapchainWaitState& st, size_t imageCount, uint32_t& outIndex,
                                                      AcquireFn&& acquireFn, WaitFn&& waitFn, ReleaseFn&& releaseFn,
                                                      int* outWaitResult = nullptr) {
  if (outWaitResult) *outWaitResult = 0;
  if (!st.pending) {
    uint32_t idx = 0;
    const int ar = acquireFn(idx);
    if (ar < 0) return SwapchainAcquireStatus::kAcquireFailed;
    st.pending = true;
    st.pendingIndex = idx;
  }
  const int wr = waitFn();
  if (outWaitResult) *outWaitResult = wr;
  if (swapchainWaitReady(wr)) {
    st.pending = false;
    if (st.pendingIndex < imageCount) {
      outIndex = st.pendingIndex;
      return SwapchainAcquireStatus::kReady;
    }
    releaseFn();  // waited successfully, so release is spec-valid even on out-of-range index
    return SwapchainAcquireStatus::kInvalidIndex;
  }
  if (wr == kXrTimeoutExpired) {
    // Keep st.pending = true and NEVER call xrReleaseSwapchainImage on an unwaited image.
    return SwapchainAcquireStatus::kTimeout;
  }
  st.pending = false;
  return SwapchainAcquireStatus::kWaitError;
}

// Never dispatch JS/GL rendering into an XR projection frame when a projection swapchain exists and
// shouldRender is true, yet acquire() failed or timed out (colorTexture == 0).
inline bool shouldDispatchXrFrame(bool shouldRender, bool hasSwapchain, uint32_t colorTexture) {
  return !(shouldRender && hasSwapchain && colorTexture == 0);
}

}  // namespace host
