// The Quest build's optional activity entry (host.json android.nonBlockingLifecycle: tools/pack.mjs then names it as
// android.app.func_name in android/app/src/main/AndroidManifest.xml; the default is native_app_glue's own
// ANativeActivity_onCreate): the glue's entry, then replacing the activity callbacks that wait for the host thread.
//
// android_native_app_glue hands each Android activity callback to the app thread (on Quest, the host thread running
// JS) and blocks Android's UI thread until that thread polls its looper: onStart, onResume, onPause, onStop,
// onNativeWindowCreated, onNativeWindowDestroyed, onDestroy (until android_main returns), onSaveInstanceState, and
// input queues/key events. While the host thread is in a long pass (evaluating the entry module, compiling shaders)
// the UI thread is held for all of it, and a key event that waits 5 s in that time is an ANR.
//
// With this entry:
//  - onStart, onResume, onPause, onStop: queued on the command pipe and the UI thread returns at once. The host
//    thread still receives every command in order (and the glue updates activityState when it processes them).
//    onPause also asks the host thread for the page's saves at its next safe point: the host writes them when it
//    gets to APP_CMD_PAUSE (app/host.cpp), which a long pass keeps it from, and Android gives the process of a closed
//    app (task removed: the system's Quit) 1 s from the pause before it kills it.
//  - onNativeWindowCreated: the ANativeWindow is acquired and queued; no wait.
//  - onNativeWindowDestroyed: queued, then the UI thread waits until the host thread has dropped its EGL surface and
//    released the window, as the stock glue does, but for at most kWindowWaitMs. A host thread that polls its looper
//    (every frame) answers within a frame, and Android tears the Surface down only after the surface on it is gone.
//    A host thread in a long pass does not answer in time: the UI thread goes on, the reference acquired in
//    onNativeWindowCreated keeps the ANativeWindow itself alive, and the host thread drops its surface when it gets
//    there (no window surface is bound during an XR session: app/host.cpp, core/xr_window_state.h). A window the
//    host thread never took is not waited for.
//  - onDestroy: marks destroying(), queues APP_CMD_DESTROY, starts the stop timer and asks for the page's saves as
//    onPause does, then gives the host thread up to kDestroyWaitMs to end the process itself, as the stock glue's
//    onDestroy waits for android_main: a host thread that polls its looper has written the saves and ended its XR
//    session well inside that, and Android kills the process of a closed app as soon as its activity is destroyed.
//    A host thread in a long pass has not; the saves asked for get a short grace past the wait if they are still not
//    written, and the UI thread returns. No android_app_free(): the android_app stays for the host thread
//    (android/main.cpp). Android deletes the ANativeActivity when this returns, so the host never reads it: what it
//    needs is copied in onCreate (quest_entry.h), and finishing the activity is serialised with onDestroy.
//  - An activity created while the last one's host thread is still ending (a relaunch right after a quit) waits on
//    the UI thread for the process to end, which the stock glue's onDestroy would have done before it: V8 starts once
//    per process, and Android starts the new activity again in a fresh one.
//  - onSaveInstanceState: nothing to save. onConfigurationChanged: nothing (the glue's handler re-reads the
//    configuration from the activity's asset manager on the host thread; nothing on Quest reads it after startup).
//  - Key input: drained on the UI thread's looper, unhandled (Quest controllers come through OpenXR; the phone build
//    has its own entry in android/phone_entry.cpp and keeps the glue's callbacks).
#if defined(__ANDROID__) || defined(HOST_ENTRY_TEST)
#include "android/quest_entry.h"
#include "core/log.h"
#include <android/asset_manager_jni.h>
#include <android/input.h>
#include <android/looper.h>
#include <android/native_activity.h>
#include <android/native_window.h>
#include <android_native_app_glue.h>
#include <jni.h>
#include <pthread.h>
#include <unistd.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

extern "C" void ANativeActivity_onCreate(ANativeActivity* activity, void* savedState, size_t savedStateSize);  // native_app_glue

namespace {
android_app* appOf(ANativeActivity* a) { return (android_app*)a->instance; }

std::atomic<bool> g_active{false};

// The activity's, copied on the UI thread in onCreate and never released: the process ends with its activity.
JavaVM* g_vm = nullptr;
jobject g_activityRef = nullptr;     // an own global ref to the NativeActivity
AAssetManager* g_assets = nullptr;   // the activity's asset manager, kept by an own global ref to its Java object
std::string g_filesDir; bool g_hasFilesDir = false;

// One mutex for what the UI thread and the host thread share here (taken after android_app::mutex, never before).
std::mutex g_mu; std::condition_variable g_cv;
ANativeActivity* g_activity = nullptr;      // null once onDestroy has run (g_mu)
std::atomic<bool> g_destroying{false};      // written under g_mu
ANativeWindow* g_hostWindow = nullptr;      // the window the host thread holds a reference to (g_mu)
std::vector<ANativeWindow*> g_retire;       // destroyed or replaced windows the host thread has yet to release (g_mu)
int g_windowWaitMs = 1000;                  // kWindowWaitMs: onNativeWindowDestroyed's longest wait

// The end of the host: onDestroy's wait and the stop timer (quest_entry.h).
std::mutex g_stopMu; std::condition_variable g_stopCv;
bool g_stopArmed = false, g_teardown = false;                      // g_stopMu
bool (*g_requestFlush)(void*) = nullptr; void* g_flushArg = nullptr;  // g_stopMu
int g_flushes = 0; bool g_finalFlush = false;                      // g_stopMu: saves written (a count), and by the teardown itself
bool g_hostDone = false;                                           // g_stopMu: the test's android_main, where the app's ends the process
int g_destroyWaitMs = 1000, g_destroyGraceMs = 500;                // kDestroyWaitMs and the grace for a flush asked for after it
int g_stopDelayMs = 5000, g_stopGraceMs = 1500;
void (*g_stopOnTimeout)() = nullptr;  // the test's, in place of _exit(0)

// Same write as native_app_glue's static android_app_write_cmd: one byte down the pipe the host thread watches.
void post(android_app* app, int8_t cmd) {
  for (;;) {
    const ssize_t n = write(app->msgwrite, &cmd, sizeof cmd);
    if (n == (ssize_t)sizeof cmd || (n < 0 && errno != EINTR)) return;
  }
}

void onStart(ANativeActivity* a) { post(appOf(a), APP_CMD_START); }
void onResume(ANativeActivity* a) { post(appOf(a), APP_CMD_RESUME); }
void onPause(ANativeActivity* a);  // below: with the saves
void onStop(ANativeActivity* a) { post(appOf(a), APP_CMD_STOP); }
void onConfigChanged(ANativeActivity*) {}

// Acquire the window so it remains valid even if onNativeWindowDestroyed returns to Android before the host thread
// finishes its current pass. Any previous pendingWindow replaced without a destroy is retired for the host thread.
void onWindowCreated(ANativeActivity* a, ANativeWindow* window) {
  android_app* app = appOf(a);
  if (window) ANativeWindow_acquire(window);
  pthread_mutex_lock(&app->mutex);
  if (app->pendingWindow) {
    { std::lock_guard<std::mutex> l(g_mu); g_retire.push_back(app->pendingWindow); }
    post(app, APP_CMD_TERM_WINDOW);
  }
  app->pendingWindow = window;
  if (window) post(app, APP_CMD_INIT_WINDOW);
  pthread_mutex_unlock(&app->mutex);
}

// Retire pendingWindow and queue APP_CMD_TERM_WINDOW, then give the host thread up to kWindowWaitMs to drop its EGL
// surface and release the window, if it holds it: the stock glue's order (the surface goes before Android tears the
// Surface down) whenever the host thread is polling. Past that the UI thread goes on; the reference acquired in
// onWindowCreated keeps the ANativeWindow alive until the host thread calls releaseWindow().
void onWindowDestroyed(ANativeActivity* a, ANativeWindow*) {
  android_app* app = appOf(a);
  pthread_mutex_lock(&app->mutex);
  ANativeWindow* const gone = app->pendingWindow;  // takeWindow() no longer hands it out from here on
  if (gone) {
    { std::lock_guard<std::mutex> l(g_mu); g_retire.push_back(gone); }
    app->pendingWindow = nullptr;
    post(app, APP_CMD_TERM_WINDOW);
  }
  pthread_mutex_unlock(&app->mutex);
  if (!gone) return;
  std::unique_lock<std::mutex> l(g_mu);
  if (g_hostWindow != gone) return;
  const auto t0 = std::chrono::steady_clock::now();
  const bool released = g_cv.wait_for(l, std::chrono::milliseconds(g_windowWaitMs), [&] { return g_hostWindow != gone; });
  const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
  l.unlock();
  if (!released) HOST_LOGW("window destroyed: the host thread still holds its surface after %lld ms (a long pass); it drops it when it gets there", ms);
  else if (ms >= 100) HOST_LOGI("window destroyed: the host thread released it after %lld ms", ms);
}

// g_stopMu held. Asks a host thread that may be in a pass to write the page's saves at its next safe point (a no-op
// for one that has nothing unsaved). False when there is nothing to ask: no page yet, or the host thread has reached
// its teardown, which starts with the saves.
bool askForSaves() { return !g_teardown && g_requestFlush && g_requestFlush(g_flushArg); }

// g_stopMu held. The page's saves, for a process about to go: true once the teardown's own flush has run; else the
// host thread is asked and given graceMs, as one that has reached its teardown is for the flush it starts with.
// *pending: whether there was anything to wait for.
bool savesBeforeTheEnd(std::unique_lock<std::mutex>& l, int graceMs, bool* pending) {
  *pending = true;
  if (g_finalFlush) return true;
  const int before = g_flushes;
  if (!askForSaves() && !g_teardown) { *pending = false; return false; }
  return g_stopCv.wait_for(l, std::chrono::milliseconds(graceMs), [&] { return g_finalFlush || g_flushes != before; });
}

void onPause(ANativeActivity* a) {
  post(appOf(a), APP_CMD_PAUSE);
  std::lock_guard<std::mutex> l(g_stopMu);
  askForSaves();
}

// Never wait in android_app_free() for however long android_main takes. Queue APP_CMD_DESTROY, start the stop timer,
// ask for the saves, and give the host thread kDestroyWaitMs to end the process (in the app this wait ends with the
// process: nothing sets g_hostDone there). The android_app stays live until android_main ends the process with
// _exit(0). The ANativeActivity is Android's to delete once this returns: g_activity goes under the lock
// finishActivity() takes.
void onDestroy(ANativeActivity* a) {
  android_app* app = appOf(a);
  { std::lock_guard<std::mutex> l(g_mu); g_destroying.store(true, std::memory_order_release); g_activity = nullptr; }
  HOST_LOGI("activity destroyed: the host thread ends the process when its teardown is done");
  post(app, APP_CMD_DESTROY);
  host::quest::armStopTimer();
  std::unique_lock<std::mutex> l(g_stopMu);
  const int before = g_flushes;
  const bool pending = askForSaves() || g_teardown;
  if (g_stopCv.wait_for(l, std::chrono::milliseconds(g_destroyWaitMs), [] { return g_hostDone; })) return;
  auto written = [&] { return g_finalFlush || g_flushes != before; };
  const bool saved = pending && g_stopCv.wait_for(l, std::chrono::milliseconds(g_destroyGraceMs), written);
  l.unlock();
  HOST_LOGW("activity destroyed: the host thread is still at it after %d ms (a long pass; saves %s); Android may end the process now",
            g_destroyWaitMs, saved ? "written" : pending ? "not confirmed" : "not pending");
}

void* onSaveState(ANativeActivity*, size_t* outLen) { if (outLen) *outLen = 0; return nullptr; }

// Every queued event is finished here, unhandled, unless the input method takes it first (pre-dispatch hands it
// back to the queue later).
int drainInput(int, int, void* data) {
  AInputQueue* queue = (AInputQueue*)data; AInputEvent* e = nullptr;
  while (AInputQueue_getEvent(queue, &e) >= 0) {
    if (AInputQueue_preDispatchEvent(queue, e)) continue;
    AInputQueue_finishEvent(queue, e, 0);
  }
  return 1;
}
void (*g_glueInputCreated)(ANativeActivity*, AInputQueue*) = nullptr;
void (*g_glueInputDestroyed)(ANativeActivity*, AInputQueue*) = nullptr;
AInputQueue* g_uiQueue = nullptr;    // the queue on the UI thread's looper (UI thread only)
AInputQueue* g_glueQueue = nullptr;  // queue handed to the glue fallback if no UI looper exists (UI thread only)
void onInputCreated(ANativeActivity* a, AInputQueue* queue) {
  if (g_uiQueue) {
    AInputQueue_detachLooper(g_uiQueue);
    g_uiQueue = nullptr;
  }
  if (!queue) return;
  ALooper* ui = ALooper_forThread();
  if (!ui) ui = ALooper_prepare(0);
  if (!ui) {
    if (g_glueInputCreated) { g_glueQueue = queue; g_glueInputCreated(a, queue); }
    return;
  }
  AInputQueue_attachLooper(queue, ui, ALOOPER_POLL_CALLBACK, drainInput, queue);
  g_uiQueue = queue;
}
void onInputDestroyed(ANativeActivity* a, AInputQueue* queue) {
  if (queue && queue == g_uiQueue) {
    AInputQueue_detachLooper(queue);
    g_uiQueue = nullptr;
    return;
  }
  if (queue && queue == g_glueQueue) {
    g_glueQueue = nullptr;
    if (g_glueInputDestroyed) g_glueInputDestroyed(a, queue);
  }
}

void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

void* stopTimer(void*) {
  sleepMs(g_stopDelayMs);
  // The page's saves before the process goes (what was written since onDestroy asked, too), then the end.
  bool pending = false, saved = false;
  { std::unique_lock<std::mutex> l(g_stopMu); saved = savesBeforeTheEnd(l, g_stopGraceMs, &pending); }
  if (g_stopOnTimeout) { g_stopOnTimeout(); return nullptr; }
  HOST_LOGW("host stop timed out (saves %s); the app closes", saved ? "written" : pending ? "not confirmed" : "not pending");
  _exit(0);
}

// The copies the host reads in place of the ANativeActivity (quest_entry.h). UI thread, in onCreate.
void copyActivity(ANativeActivity* activity) {
  g_vm = activity->vm;
  if (activity->internalDataPath) { g_filesDir = activity->internalDataPath; g_hasFilesDir = true; }
  g_assets = activity->assetManager;
  JNIEnv* e = activity->env;
  if (!e || !activity->clazz) return;
  g_activityRef = e->NewGlobalRef(activity->clazz);
  // The asset manager's Java object is what keeps the native one alive, and the activity's own reference to it goes
  // with the ANativeActivity: hold one for the process (as the phone host does: android/phone_host.cpp).
  jclass c = e->GetObjectClass(activity->clazz);
  jmethodID m = c ? e->GetMethodID(c, "getAssets", "()Landroid/content/res/AssetManager;") : nullptr;
  jobject am = m ? e->CallObjectMethod(activity->clazz, m) : nullptr;
  if (e->ExceptionCheck()) { e->ExceptionClear(); am = nullptr; }
  if (am) { if (AAssetManager* held = AAssetManager_fromJava(e, e->NewGlobalRef(am))) g_assets = held; e->DeleteLocalRef(am); }
  else HOST_LOGW("activity entry: no AssetManager from the activity; using its native one unheld");
  if (c) e->DeleteLocalRef(c);
}
}  // namespace

namespace host {
namespace quest {

bool active() { return g_active.load(std::memory_order_acquire); }
bool destroying() { return g_destroying.load(std::memory_order_acquire); }

JavaVM* javaVm(android_app* app) { return active() ? g_vm : app->activity->vm; }
jobject activityObject(android_app* app) { return active() ? g_activityRef : app->activity->clazz; }
AAssetManager* assetManager(android_app* app) { return active() ? g_assets : app->activity->assetManager; }
const char* filesDir(android_app* app) { return active() ? (g_hasFilesDir ? g_filesDir.c_str() : nullptr) : app->activity->internalDataPath; }

void finishActivity(android_app* app) {
  if (!active()) { ANativeActivity_finish(app->activity); return; }
  // onDestroy clears g_activity under this lock before Android may delete it. The finish itself is one write to the
  // activity's pipe.
  std::lock_guard<std::mutex> l(g_mu);
  if (g_activity) ANativeActivity_finish(g_activity);
}

ANativeWindow* takeWindow(android_app* app) {
  ANativeWindow* w = nullptr;
  pthread_mutex_lock(&app->mutex);
  if (app->window && app->window == app->pendingWindow) {
    w = app->window;
    ANativeWindow_acquire(w);
    std::lock_guard<std::mutex> l(g_mu); g_hostWindow = w;
  }
  pthread_mutex_unlock(&app->mutex);
  return w;
}

void releaseWindow(android_app*, ANativeWindow* bound) {
  std::vector<ANativeWindow*> retired;
  { std::lock_guard<std::mutex> l(g_mu); retired.swap(g_retire); }
  if (bound) ANativeWindow_release(bound);
  for (ANativeWindow* w : retired) ANativeWindow_release(w);
  { std::lock_guard<std::mutex> l(g_mu); if (bound && g_hostWindow == bound) g_hostWindow = nullptr; }
  g_cv.notify_all();  // onNativeWindowDestroyed may go on: nothing of this thread's is left on the window
}

void armStopTimer() {
  std::lock_guard<std::mutex> l(g_stopMu);
  if (g_stopArmed) return;
  g_stopArmed = true;
  pthread_t t;
  if (pthread_create(&t, nullptr, stopTimer, nullptr) != 0) { HOST_LOGW("stop timer: no thread; a teardown that hangs is not ended"); return; }
  pthread_detach(t);
}

void setStopFlush(bool (*requestFlush)(void*), void* arg) {
  std::lock_guard<std::mutex> l(g_stopMu);
  g_requestFlush = requestFlush; g_flushArg = arg;
}
void savesFlushed(bool atTeardown) {
  if (!active()) return;
  { std::lock_guard<std::mutex> l(g_stopMu); g_flushes++; if (atTeardown) g_finalFlush = true; }
  g_stopCv.notify_all();
}
void hostTeardown() {
  std::lock_guard<std::mutex> l(g_stopMu);
  g_teardown = true; g_requestFlush = nullptr; g_flushArg = nullptr;
}

#ifdef HOST_ENTRY_TEST
void setStopTimerForTest(int delayMs, int graceMs, void (*onTimeout)()) {
  std::lock_guard<std::mutex> l(g_stopMu);
  g_stopDelayMs = delayMs; g_stopGraceMs = graceMs; g_stopOnTimeout = onTimeout;
  g_stopArmed = false; g_teardown = false; g_flushes = 0; g_finalFlush = false; g_hostDone = false;
}
void setWindowWaitForTest(int ms) { g_windowWaitMs = ms; }
void setDestroyWaitForTest(int waitMs, int graceMs) { std::lock_guard<std::mutex> l(g_stopMu); g_destroyWaitMs = waitMs; g_destroyGraceMs = graceMs; }
void hostDoneForTest() { { std::lock_guard<std::mutex> l(g_stopMu); g_hostDone = true; } g_stopCv.notify_all(); }
#endif

}  // namespace quest
}  // namespace host

extern "C" JNIEXPORT void webxrhost_onCreateQuest(ANativeActivity* activity, void* savedState, size_t savedStateSize) {
  // One host per process: V8 starts once (android/main.cpp). A second activity here is a relaunch that caught the
  // last one's host thread still ending (onDestroy did not wait for it): hold the UI thread, as the stock glue's
  // onDestroy would have, until that thread or the stop timer ends the process. Android then starts this activity
  // again in a new process; nothing of this one's teardown (its save flush) is cut short.
  static bool created = false;  // UI thread
  if (created) {
    if (!host::quest::destroying()) {
      // A relaunch that overtook the last activity's onDestroy. android_main's own check would end the process the
      // same way (the stock entry's does); here the page's saves are asked for first.
      HOST_LOGW("activity created again in a running process (V8 cannot start twice): the app closes");
      { std::unique_lock<std::mutex> l(g_stopMu); bool pending = false; savesBeforeTheEnd(l, g_destroyGraceMs, &pending); }
      _exit(0);
    }
    HOST_LOGI("activity created while the last one's host is still ending: waiting for this process to end");
    host::quest::armStopTimer();
    for (;;) pause();
  }
  created = true;
  copyActivity(activity);
  { std::lock_guard<std::mutex> l(g_mu); g_activity = activity; }
  g_active.store(true, std::memory_order_release);  // before the glue starts android_main
  ANativeActivity_onCreate(activity, savedState, savedStateSize);
  if (!activity->instance) { g_active.store(false, std::memory_order_release); return; }  // the glue could not start its thread: its callbacks stay as they are
  HOST_LOGI("activity entry: callbacks that do not wait for the host thread (host.json android.nonBlockingLifecycle)");
  ANativeActivityCallbacks* cb = activity->callbacks;
  cb->onStart = onStart; cb->onResume = onResume; cb->onPause = onPause; cb->onStop = onStop;
  cb->onNativeWindowCreated = onWindowCreated;
  cb->onNativeWindowDestroyed = onWindowDestroyed;
  cb->onDestroy = onDestroy;
  cb->onSaveInstanceState = onSaveState;
  cb->onConfigurationChanged = onConfigChanged;
  g_glueInputCreated = cb->onInputQueueCreated; g_glueInputDestroyed = cb->onInputQueueDestroyed;
  cb->onInputQueueCreated = onInputCreated; cb->onInputQueueDestroyed = onInputDestroyed;
}
#endif
