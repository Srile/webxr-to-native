#pragma once
// The Quest's optional activity entry (host.json android.nonBlockingLifecycle; android/quest_entry.cpp), and what the
// host reads of its activity through it. Without the switch the manifest names native_app_glue's own
// ANativeActivity_onCreate, active() is false, and everything here reads through to the activity and the stock glue.
#if defined(__ANDROID__) || defined(HOST_ENTRY_TEST)
#include <android/native_window.h>
#include <jni.h>
struct android_app;
struct AAssetManager;

namespace host {
namespace quest {

// True when the activity came through webxrhost_onCreateQuest: its callbacks do not wait for the host thread.
bool active();

// What the host needs of the activity. With the entry active these are copies taken on the UI thread in onCreate and
// held for the process: Android deletes the ANativeActivity (its global refs, its data path, its pipes) as soon as
// onDestroy returns, and that onDestroy does not wait for a host thread that may still be starting up. Without the
// entry they are the activity's own fields, as the stock glue keeps them valid until android_main returns.
JavaVM* javaVm(android_app* app);
jobject activityObject(android_app* app);
AAssetManager* assetManager(android_app* app);
const char* filesDir(android_app* app);  // null when the activity has none
// ANativeActivity_finish; with the entry active, nothing once the activity is being destroyed (never on a deleted one).
void finishActivity(android_app* app);

// True once Android's UI thread has entered onDestroy.
bool destroying();

// The host thread's side of the window hand-over (APP_CMD_INIT_WINDOW / APP_CMD_TERM_WINDOW in android/main.cpp).
// takeWindow: a reference to the current window if it is still live (not destroyed or replaced since it was queued),
// else nullptr. releaseWindow: called once the EGL surface is gone; drops the host thread's reference and every
// window retired meanwhile, and lets a UI thread waiting in onNativeWindowDestroyed go.
ANativeWindow* takeWindow(android_app* app);
void releaseWindow(android_app* app, ANativeWindow* bound);

// The end of the host. onDestroy gives the host thread 1 s to end the process (android_main does, when its teardown
// is done). The stop timer, started in onDestroy (and by android_main when its loop ends on its own), ends the
// process 5 s later if the host thread has not by then. Android may end it sooner (1 s after the pause of an app the
// system closes), so the page's saves are asked for in onPause, in onDestroy and by the stop timer: a host thread
// in a pass is asked through requestFlush (any thread; true when a flush was requested) and answers with
// savesFlushed(false) at its next safe point; a host thread that has reached its teardown (hostTeardown(), which
// also retires requestFlush) flushes first thing there and says savesFlushed(true). Either gets a short grace
// before onDestroy returns or the stop timer ends the process.
void armStopTimer();
void setStopFlush(bool (*requestFlush)(void*), void* arg);
void savesFlushed(bool atTeardown);
void hostTeardown();

#ifdef HOST_ENTRY_TEST
// host/tests/activity_entry_test.cpp: the stop timer's delay and grace with a callback in place of _exit(0) (and a
// fresh end-of-host state), the waits of onNativeWindowDestroyed and onDestroy, and the end of the test's
// android_main, which the app's marks by ending the process.
void setStopTimerForTest(int delayMs, int graceMs, void (*onTimeout)());
void setWindowWaitForTest(int ms);
void setDestroyWaitForTest(int waitMs, int graceMs);
void hostDoneForTest();
#endif

}  // namespace quest
}  // namespace host
#endif
