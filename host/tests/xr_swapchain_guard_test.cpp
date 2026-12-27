// Unit tests for OpenXR swapchain timeout, state-machine, and endFrame/dispatch safety guards
// (host/core/xr_swapchain_guard.h).
#include "core/xr_swapchain_guard.h"
#include <openxr/openxr.h>
#include <cassert>
#include <cstdio>

// The header spells OpenXR's two result codes out; they are checked here against the real ones.
static_assert((int)XR_SUCCESS == host::kXrSuccess && (int)XR_TIMEOUT_EXPIRED == host::kXrTimeoutExpired, "OpenXR result codes");

int main() {
  // 1. Bounded swapchain wait timeout & strict XR_SUCCESS check (XR_TIMEOUT_EXPIRED must NOT count as ready).
  {
    assert(host::kSwapchainWaitNs > 0 && host::kSwapchainWaitNs <= 5000000000LL);
    assert(XR_SUCCEEDED(XR_TIMEOUT_EXPIRED));  // why XR_SUCCEEDED is not the test for a waited image
    assert(host::swapchainWaitReady((int)XR_SUCCESS));
    assert(!host::swapchainWaitReady((int)XR_TIMEOUT_EXPIRED));
    assert(!host::swapchainWaitReady((int)XR_SESSION_LOSS_PENDING));  // a success code as well, and no image
    assert(!host::swapchainWaitReady((int)XR_ERROR_VALIDATION_FAILURE));
    assert(!host::swapchainWaitReady((int)XR_ERROR_CALL_ORDER_INVALID));
  }

  // 2. End-frame swapchain null, serial, view-count, and frame-dispatch guards.
  {
    assert(host::canReleaseEndFrameSwapchain(42u, true));
    assert(!host::canReleaseEndFrameSwapchain(42u, false));
    assert(!host::canReleaseEndFrameSwapchain(0u, true));
    assert(!host::canReleaseEndFrameSwapchain(0u, false));

    // Mid-frame swapchain recreation (session.end() + session.start()): serial mismatch must refuse release/submit.
    assert(host::canReleaseEndFrameSwapchain(42u, true, 3u, 3u));
    assert(!host::canReleaseEndFrameSwapchain(42u, true, 3u, 4u));
    assert(!host::canReleaseEndFrameSwapchain(42u, true, 0u, 4u));
    assert(!host::canReleaseEndFrameSwapchain(42u, true, 3u, 0u));

    // Projection submission also requires >= 2 located views.
    assert(host::canSubmitEndFrameProjection(true, 2u));
    assert(!host::canSubmitEndFrameProjection(true, 1u));
    assert(!host::canSubmitEndFrameProjection(true, 0u));
    assert(!host::canSubmitEndFrameProjection(false, 2u));

    // Frame dispatch guard: skip draw when shouldRender + swapchain + colorTexture == 0.
    assert(host::shouldDispatchXrFrame(true, true, 42u));
    assert(!host::shouldDispatchXrFrame(true, true, 0u));
    assert(host::shouldDispatchXrFrame(false, true, 0u));
    assert(host::shouldDispatchXrFrame(true, false, 0u));
  }

  // 3. OpenXR 1.0/1.1 swapchain wait state machine: on XR_TIMEOUT_EXPIRED (+1), NEVER call
  //    xrReleaseSwapchainImage on the unwaited image; retain pendingIndex and retry wait on the next frame.
  {
    host::SwapchainWaitState st;
    uint32_t outIdx = 99;
    int acquireCalls = 0, waitCalls = 0, releaseCalls = 0, waitRes = 0;

    // Frame 1: acquire returns slot 2, wait times out (+1) -> must NOT release, stays pending.
    auto r1 = host::swapchainAcquireAndWait(
        st, 3, outIdx,
        [&](uint32_t& idx) { ++acquireCalls; idx = 2; return 0; },
        [&]() { ++waitCalls; return (int)XR_TIMEOUT_EXPIRED; },
        [&]() { ++releaseCalls; }, &waitRes);
    assert(r1 == host::SwapchainAcquireStatus::kTimeout);
    assert(waitRes == host::kXrTimeoutExpired);
    assert(acquireCalls == 1 && waitCalls == 1 && releaseCalls == 0);
    assert(st.pending && st.pendingIndex == 2);

    // Frame 2: pending slot 2 -> MUST NOT call acquire again, retries wait, succeeds with index 2.
    auto r2 = host::swapchainAcquireAndWait(
        st, 3, outIdx,
        [&](uint32_t& idx) { ++acquireCalls; idx = 0; return 0; },
        [&]() { ++waitCalls; return (int)XR_SUCCESS; },
        [&]() { ++releaseCalls; }, &waitRes);
    assert(r2 == host::SwapchainAcquireStatus::kReady);
    assert(outIdx == 2 && !st.pending);
    assert(acquireCalls == 1 && waitCalls == 2 && releaseCalls == 0);

    // Frame 3: wait fails with negative OpenXR error -> clears pending without releasing unwaited slot.
    auto r3 = host::swapchainAcquireAndWait(
        st, 3, outIdx,
        [&](uint32_t& idx) { ++acquireCalls; idx = 1; return 0; },
        [&]() { ++waitCalls; return (int)XR_ERROR_RUNTIME_FAILURE; },
        [&]() { ++releaseCalls; }, &waitRes);
    assert(r3 == host::SwapchainAcquireStatus::kWaitError);
    assert(waitRes == (int)XR_ERROR_RUNTIME_FAILURE && !st.pending && releaseCalls == 0);

    // Frame 4: wait succeeds with out-of-range index -> waited, so release IS valid and called.
    auto r4 = host::swapchainAcquireAndWait(
        st, 3, outIdx,
        [&](uint32_t& idx) { ++acquireCalls; idx = 9; return 0; },
        [&]() { ++waitCalls; return (int)XR_SUCCESS; },
        [&]() { ++releaseCalls; }, &waitRes);
    assert(r4 == host::SwapchainAcquireStatus::kInvalidIndex);
    assert(!st.pending && releaseCalls == 1);

    // Frame 5: acquire failure does not call wait or release.
    auto r5 = host::swapchainAcquireAndWait(
        st, 3, outIdx,
        [&](uint32_t&) { ++acquireCalls; return (int)XR_ERROR_CALL_ORDER_INVALID; },  // every image already acquired
        [&]() { ++waitCalls; return (int)XR_SUCCESS; },
        [&]() { ++releaseCalls; }, &waitRes);
    assert(r5 == host::SwapchainAcquireStatus::kAcquireFailed);
    assert(waitCalls == 4 && releaseCalls == 1 && !st.pending);

    // Reset clears pending state (called on destroySwapchain).
    st.pending = true;
    st.pendingIndex = 1;
    st.reset();
    assert(!st.pending && st.pendingIndex == 0);
  }

  puts("xr_swapchain_guard_test: ok");
  return 0;
}
