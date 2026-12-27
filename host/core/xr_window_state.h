#pragma once
// Tracks whether the Android Activity ANativeWindow currently has an EGL window surface bound, for the Quest's
// optional activity entry (host.json android.nonBlockingLifecycle, android/quest_entry.cpp). Not enabled (the
// default, and always on the phone): every answer is the stock one, and app/host.cpp binds the window whenever
// Android hands one over and drops its surface whenever Android takes it back, as it always has.
//
// On Quest, VR renders through the 16x16 EGL pbuffer and OpenXR swapchains (gl/egl.h). With the stock glue the
// window surface stays bound through a session and Host::onWindowLost() drops it (eglMakeCurrent(pbuffer) +
// eglDestroySurface) while Android's UI thread waits. The optional entry's UI thread waits only so long, so a host
// thread in a long pass would drop the surface after Android has torn the Surface down.
//
// Unbinding the EGL window surface in Host::xrBegin() (while the Surface is alive) and skipping bindWindow while
// xrActive_ keeps the pbuffer current throughout VR and makes Host::onWindowLost() a zero-sync no-op during VR.
// Leaving VR (Host::xrEnd()), or a session that fails to start, rebinds the window surface if the Android window is
// still live.
namespace host {

class XrWindowState {
 public:
  enum XrBeginAction { kNone = 0, kUnbindWindow = 1, kMakeCurrentPbuffer = 2 };

  bool enabled() const { return enabled_; }
  void setEnabled(bool on) { enabled_ = on; }
  bool windowBound() const { return windowBound_; }
  void setWindowBound(bool bound) { windowBound_ = bound; }

  // Called on APP_CMD_INIT_WINDOW: bind the Android window to EGL on phone or in flat mode, never during Quest VR.
  bool shouldBindOnWindow(bool phone, bool hasWindow, bool nativeClear, bool eglUp, bool xrActive) const {
    return hasWindow && !nativeClear && eglUp && (phone || !xrActive);
  }

  // Called on APP_CMD_TERM_WINDOW: only sync unbindWindow to the GL thread when an EGL window surface is actually bound.
  // Not enabled: always, as the stock path does (Egl::unbindWindow does nothing without a surface).
  bool onWindowLost(bool eglUp) {
    if (!enabled_) return eglUp;
    if (!eglUp || !windowBound_) return false;
    windowBound_ = false;
    return true;
  }

  // Called in Host::xrBegin() for its createSwapchain GL sync: unbind any Quest window surface and ensure pbuffer is current.
  XrBeginAction onXrBegin(bool phone) {
    if (!enabled_ || phone) return kNone;
    if (windowBound_) {
      windowBound_ = false;
      return kUnbindWindow;
    }
    return kMakeCurrentPbuffer;
  }

  // Called in Host::xrEnd() for its destroySwapchain GL sync: rebind the Android window if returning to flat mode.
  bool onXrEnd(bool phone, bool hasWindow, bool nativeClear, bool eglUp) const {
    return enabled_ && !phone && hasWindow && !nativeClear && eglUp && !windowBound_;
  }

 private:
  bool enabled_ = false, windowBound_ = false;
};

}  // namespace host
