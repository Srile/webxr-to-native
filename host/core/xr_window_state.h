#pragma once
// Tracks whether the Android Activity ANativeWindow currently has an EGL window surface bound.
//
// On Quest, VR renders through the 16x16 EGL pbuffer and OpenXR swapchains (gl/egl.h). Binding the Android
// SurfaceView ANativeWindow into EGL at startup and leaving it current during VR means that when the app closes or
// loses its window, Host::onWindowLost() blocks in glq::sync("unbindWindow") calling eglMakeCurrent(pbuffer) +
// eglDestroySurface(window_) against the torn-down Surface.
//
// Unbinding the EGL window surface in Host::xrBegin() (while the Surface is alive) and skipping bindWindow while
// xrActive_ keeps the pbuffer current throughout VR and makes Host::onWindowLost() a zero-sync no-op during VR.
// Leaving VR (Host::xrEnd()) rebinds the window surface if the Android window is still live.
namespace host {

class XrWindowState {
 public:
  enum XrBeginAction { kNone = 0, kUnbindWindow = 1, kMakeCurrentPbuffer = 2 };

  bool windowBound() const { return windowBound_; }
  void setWindowBound(bool bound) { windowBound_ = bound; }

  // Called on APP_CMD_INIT_WINDOW: bind the Android window to EGL on phone or in flat mode, never during Quest VR.
  bool shouldBindOnWindow(bool phone, bool hasWindow, bool nativeClear, bool eglUp, bool xrActive) const {
    return hasWindow && !nativeClear && eglUp && (phone || !xrActive);
  }

  // Called on APP_CMD_TERM_WINDOW: only sync unbindWindow to the GL thread when an EGL window surface is actually bound.
  bool onWindowLost(bool eglUp) {
    if (!eglUp || !windowBound_) return false;
    windowBound_ = false;
    return true;
  }

  // Called in Host::xrBegin() inside the createSwapchain GL sync: unbind any Quest window surface and ensure pbuffer is current.
  XrBeginAction onXrBegin(bool phone) {
    if (phone) return kNone;
    if (windowBound_) {
      windowBound_ = false;
      return kUnbindWindow;
    }
    return kMakeCurrentPbuffer;
  }

  // Called in Host::xrEnd() inside the destroySwapchain GL sync: rebind the Android window if returning to flat mode.
  bool onXrEnd(bool phone, bool hasWindow, bool nativeClear, bool eglUp) const {
    return !phone && hasWindow && !nativeClear && eglUp && !windowBound_;
  }

 private:
  bool windowBound_ = false;
};

}  // namespace host
