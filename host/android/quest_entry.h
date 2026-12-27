#pragma once
#ifdef __ANDROID__
#include <android/native_window.h>
struct android_app;

namespace host {
namespace quest {

// True once Android's UI thread has entered onDestroy (the ANativeActivity* may be freed as soon as onDestroy returns).
bool destroying();

// Own JNI global ref to the NativeActivity Java object (taken in webxrhost_onCreateQuest so Android deleting its own
// NativeCode ref after onDestroy returns cannot invalidate JNI calls from a host pass still winding down).
void* activityRef();

// Acquires a reference to the current window for the host thread if it is still live (not yet destroyed or replaced).
// Returns nullptr if the window was already destroyed before the host thread took it.
ANativeWindow* takeWindow(android_app* app);

// Releases the host thread's bound window (called after unbinding its EGL surface) and any windows retired while the
// host thread was busy.
void releaseWindow(android_app* app, ANativeWindow* bound);

// Starts the 5-second stop timer (at most once per activity) that ends the process with _exit(0) if shutdown hangs.
// Called on the UI thread in onDestroy and again in android_main as a fallback.
void armStopTimer();

// Test hooks (host/tests/activity_entry_test.cpp): override the stop timer delay/callback so the test can prove
// onDestroy starts the timer on the UI thread without killing the test process.
void setStopTimerForTest(int delayMs, void (*onTimeout)());

}  // namespace quest
}  // namespace host
#endif
