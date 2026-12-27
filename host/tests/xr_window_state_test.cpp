// Proves that with host.json android.nonBlockingLifecycle (XrWindowState enabled) Quest VR unbinds the Android EGL
// window surface in xrBegin() (switching to pbuffer) so APP_CMD_TERM_WINDOW / Host::onWindowLost() during VR requires
// zero GL syncs, while flat mode, xrEnd() rebinding, a session that fails to start, and phone mode keep their window
// surface lifecycle intact; and that without it (the default) every answer is the stock path's.
#include "core/xr_window_state.h"
#include <cstdio>
#include <cstdlib>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "xr_window_state_test: FAILED %s (line %d)\n", #x, __LINE__); exit(1); } } while (0)

int main() {
  // 1. Quest VR lifecycle: window bound at startup -> xrBegin unbinds it -> onWindowLost during VR does zero GL syncs.
  {
    host::XrWindowState s; s.setEnabled(true);
    CHECK(!s.windowBound());
    CHECK(s.shouldBindOnWindow(/*phone=*/false, /*hasWindow=*/true, /*nativeClear=*/false, /*eglUp=*/true, /*xrActive=*/false));
    s.setWindowBound(true);
    CHECK(s.windowBound());

    // Entering VR unbinds the Android window surface while it is still alive.
    CHECK(s.onXrBegin(/*phone=*/false) == host::XrWindowState::kUnbindWindow);
    CHECK(!s.windowBound());

    // A second xrBegin when already unbound still ensures pbuffer is current.
    CHECK(s.onXrBegin(/*phone=*/false) == host::XrWindowState::kMakeCurrentPbuffer);
    CHECK(!s.windowBound());

    // A window recreated while in VR is NOT bound to EGL.
    CHECK(!s.shouldBindOnWindow(/*phone=*/false, /*hasWindow=*/true, /*nativeClear=*/false, /*eglUp=*/true, /*xrActive=*/true));
    CHECK(!s.windowBound());

    // APP_CMD_TERM_WINDOW during VR must NOT trigger glq::sync("unbindWindow").
    CHECK(!s.onWindowLost(/*eglUp=*/true));
    CHECK(!s.windowBound());
  }

  // 2. Quest xrEnd() returns to flat mode: rebinds the window if still live, then onWindowLost unbinds it cleanly.
  {
    host::XrWindowState s; s.setEnabled(true);
    s.setWindowBound(true);
    CHECK(s.onXrBegin(/*phone=*/false) == host::XrWindowState::kUnbindWindow);
    CHECK(s.onXrEnd(/*phone=*/false, /*hasWindow=*/true, /*nativeClear=*/false, /*eglUp=*/true));
    s.setWindowBound(true);
    CHECK(s.onWindowLost(/*eglUp=*/true));
    CHECK(!s.windowBound());
    // Repeated onWindowLost is a no-op.
    CHECK(!s.onWindowLost(/*eglUp=*/true));
  }

  // 3. Quest xrEnd() after window was already lost during VR: does NOT try to rebind a null window.
  {
    host::XrWindowState s; s.setEnabled(true);
    s.setWindowBound(true);
    CHECK(s.onXrBegin(/*phone=*/false) == host::XrWindowState::kUnbindWindow);
    CHECK(!s.onWindowLost(/*eglUp=*/true));
    CHECK(!s.onXrEnd(/*phone=*/false, /*hasWindow=*/false, /*nativeClear=*/false, /*eglUp=*/true));
  }

  // 4. Phone mode and native-clear mode keep existing behaviour.
  {
    host::XrWindowState s; s.setEnabled(true);
    CHECK(s.shouldBindOnWindow(/*phone=*/true, /*hasWindow=*/true, /*nativeClear=*/false, /*eglUp=*/true, /*xrActive=*/false));
    s.setWindowBound(true);
    CHECK(s.onXrBegin(/*phone=*/true) == host::XrWindowState::kNone);
    CHECK(s.windowBound());
    CHECK(s.onWindowLost(/*eglUp=*/true));
    CHECK(!s.windowBound());

    CHECK(!s.shouldBindOnWindow(/*phone=*/false, /*hasWindow=*/true, /*nativeClear=*/true, /*eglUp=*/true, /*xrActive=*/false));
  }

  // 5. A session that fails to start (Host::xrBegin's createSwapchain): the window unbound for it is bound again, and
  //    a later window loss drops that surface; with no window left there is nothing to bind or drop.
  {
    host::XrWindowState s; s.setEnabled(true);
    s.setWindowBound(true);
    CHECK(s.onXrBegin(/*phone=*/false) == host::XrWindowState::kUnbindWindow);
    s.setWindowBound(true);  // Host::xrBegin: bindWindowOrDrop() succeeded after the failure
    CHECK(s.onWindowLost(/*eglUp=*/true));
    s.setWindowBound(true);
    CHECK(s.onXrBegin(/*phone=*/false) == host::XrWindowState::kUnbindWindow);
    s.setWindowBound(false);  // the rebind failed too (its surface dropped again): nothing bound
    CHECK(!s.onWindowLost(/*eglUp=*/true));
  }

  // 6. Not enabled (the default; the stock glue): xrBegin and xrEnd leave the window surface alone, and a window
  //    loss always drops it (Egl::unbindWindow is a no-op without one), whatever was recorded.
  {
    host::XrWindowState s;
    CHECK(!s.enabled());
    CHECK(s.onXrBegin(/*phone=*/false) == host::XrWindowState::kNone);
    CHECK(!s.onXrEnd(/*phone=*/false, /*hasWindow=*/true, /*nativeClear=*/false, /*eglUp=*/true));
    CHECK(s.onWindowLost(/*eglUp=*/true));
    CHECK(s.onWindowLost(/*eglUp=*/true));
    CHECK(!s.onWindowLost(/*eglUp=*/false));
    s.setWindowBound(true);
    CHECK(s.onXrBegin(/*phone=*/false) == host::XrWindowState::kNone);
    CHECK(s.windowBound());
  }

  puts("xr_window_state_test: ok");
  return 0;
}
