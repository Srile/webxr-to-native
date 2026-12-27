// The Quest build's activity entry (android.app.func_name in android/app/src/main/AndroidManifest.xml):
// native_app_glue's ANativeActivity_onCreate, then replacing the activity callbacks that must never wait for the host
// thread.
//
// android_native_app_glue hands each Android activity callback to the app thread (on Quest, the host thread running
// JS) and blocks Android's UI thread until that thread polls its looper: onStart, onResume, onPause, onStop,
// onNativeWindowCreated, onNativeWindowDestroyed, onDestroy, onSaveInstanceState, and input queues/key events.
// When the host thread is in a long pass (evaluating the entry module, compiling shaders, or running a heavy task),
// blocking the UI thread for > 5 s triggers an ANR (in onSurfaceCreatedNative, onStartNative, unloadNativeCode, or
// input dispatch).
//
// So on the Quest, no activity callback waits for the host thread:
//  - onStart, onResume, onPause, onStop: queued on the command pipe and the UI thread returns immediately. The host
//    thread still receives every command in order (and the glue updates activityState when it processes them).
//  - onNativeWindowCreated / onNativeWindowDestroyed: each ANativeWindow is acquired with ANativeWindow_acquire before
//    queueing, and onNativeWindowDestroyed retires it to a list and queues APP_CMD_TERM_WINDOW without waiting. Our
//    reference keeps the ANativeWindow alive until the host thread unbinds its EGL surface and calls releaseWindow().
//  - onDestroy: marks destroying(), queues APP_CMD_DESTROY, starts the 5-second stop timer on the UI thread
//    immediately, and returns without calling android_app_free() (android_app stays valid until android_main ends the
//    process with _exit(0), and a JNI global ref keeps the Java Activity alive while a pass winds down).
//  - onSaveInstanceState: nothing to save (an activity recreated in the same process exits in android/main.cpp).
//  - Key input: drained on the UI thread's looper, unhandled (Quest controllers come through OpenXR; the phone build
//    has its own entry in android/phone_entry.cpp and keeps the glue's callbacks).
#ifdef __ANDROID__
#include "android/quest_entry.h"
#include "core/log.h"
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
#include <thread>
#include <vector>

extern "C" void ANativeActivity_onCreate(ANativeActivity* activity, void* savedState, size_t savedStateSize);  // native_app_glue

namespace {
android_app* appOf(ANativeActivity* a) { return (android_app*)a->instance; }

std::atomic<bool> g_destroying{false};
std::atomic<bool> g_stopTimerArmed{false};
int g_stopDelayMs = 5000;
void (*g_stopOnTimeout)() = nullptr;
jobject g_activityRef = nullptr;
std::vector<ANativeWindow*> g_retire;  // windows waiting for the host thread to release (guarded by app->mutex)

// Same write as native_app_glue's static android_app_write_cmd: one byte down the pipe the host thread watches.
void post(android_app* app, int8_t cmd) {
  for (;;) {
    const ssize_t n = write(app->msgwrite, &cmd, sizeof cmd);
    if (n == (ssize_t)sizeof cmd || (n < 0 && errno != EINTR)) return;
  }
}

void onStart(ANativeActivity* a) { post(appOf(a), APP_CMD_START); }
void onResume(ANativeActivity* a) { post(appOf(a), APP_CMD_RESUME); }
void onPause(ANativeActivity* a) { post(appOf(a), APP_CMD_PAUSE); }
void onStop(ANativeActivity* a) { post(appOf(a), APP_CMD_STOP); }

// Acquire the window so it remains valid even if onNativeWindowDestroyed returns to Android before the host thread
// finishes its current pass. Any previous pendingWindow replaced without a destroy is retired for the host thread.
void onWindowCreated(ANativeActivity* a, ANativeWindow* window) {
  android_app* app = appOf(a);
  if (window) ANativeWindow_acquire(window);
  pthread_mutex_lock(&app->mutex);
  if (app->pendingWindow) {
    g_retire.push_back(app->pendingWindow);
    post(app, APP_CMD_TERM_WINDOW);
  }
  app->pendingWindow = window;
  if (window) post(app, APP_CMD_INIT_WINDOW);
  pthread_mutex_unlock(&app->mutex);
}

// Retire pendingWindow without waiting on the host thread: our acquired reference keeps the ANativeWindow alive until
// the host thread processes APP_CMD_TERM_WINDOW, destroys its EGL window surface, and calls releaseWindow().
void onWindowDestroyed(ANativeActivity* a, ANativeWindow* window) {
  (void)window;
  android_app* app = appOf(a);
  pthread_mutex_lock(&app->mutex);
  if (app->pendingWindow) {
    g_retire.push_back(app->pendingWindow);
    app->pendingWindow = nullptr;
    post(app, APP_CMD_TERM_WINDOW);
  }
  pthread_mutex_unlock(&app->mutex);
}

// Never block the UI thread in android_app_free() waiting for android_main to finish. Queue APP_CMD_DESTROY and start
// the 5-second stop timer right here on the UI thread; android_app stays live until android_main ends the process with
// _exit(0).
void onDestroy(ANativeActivity* a) {
  android_app* app = appOf(a);
  g_destroying.store(true, std::memory_order_release);
  post(app, APP_CMD_DESTROY);
  host::quest::armStopTimer();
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
}  // namespace

namespace host {
namespace quest {

bool destroying() { return g_destroying.load(std::memory_order_acquire); }
void* activityRef() { return (void*)g_activityRef; }

ANativeWindow* takeWindow(android_app* app) {
  ANativeWindow* w = nullptr;
  pthread_mutex_lock(&app->mutex);
  if (app->window && app->window == app->pendingWindow) {
    w = app->window;
    ANativeWindow_acquire(w);
  }
  pthread_mutex_unlock(&app->mutex);
  return w;
}

void releaseWindow(android_app* app, ANativeWindow* bound) {
  if (bound) ANativeWindow_release(bound);
  std::vector<ANativeWindow*> retired;
  pthread_mutex_lock(&app->mutex);
  retired.swap(g_retire);
  pthread_mutex_unlock(&app->mutex);
  for (ANativeWindow* w : retired) ANativeWindow_release(w);
}

void armStopTimer() {
  if (g_stopTimerArmed.exchange(true, std::memory_order_acq_rel)) return;
  const int delayMs = g_stopDelayMs;
  void (*const cb)() = g_stopOnTimeout;
  std::thread([delayMs, cb] {
    std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
    if (cb) { cb(); return; }
    HOST_LOGW("host stop timed out; the app closes");
    _exit(0);
  }).detach();
}

void setStopTimerForTest(int delayMs, void (*onTimeout)()) {
  g_stopDelayMs = delayMs;
  g_stopOnTimeout = onTimeout;
  g_stopTimerArmed.store(false, std::memory_order_release);
}

}  // namespace quest
}  // namespace host

extern "C" JNIEXPORT void webxrhost_onCreateQuest(ANativeActivity* activity, void* savedState, size_t savedStateSize) {
  g_destroying.store(false, std::memory_order_release);
  g_stopTimerArmed.store(false, std::memory_order_release);
  g_retire.clear();
  g_uiQueue = nullptr;
  g_glueQueue = nullptr;
  g_activityRef = (activity->env && activity->clazz) ? activity->env->NewGlobalRef(activity->clazz) : nullptr;
  ANativeActivity_onCreate(activity, savedState, savedStateSize);
  if (!activity->instance) return;  // the glue could not start its thread: its callbacks stay as they are
  ANativeActivityCallbacks* cb = activity->callbacks;
  cb->onStart = onStart; cb->onResume = onResume; cb->onPause = onPause; cb->onStop = onStop;
  cb->onNativeWindowCreated = onWindowCreated;
  cb->onNativeWindowDestroyed = onWindowDestroyed;
  cb->onDestroy = onDestroy;
  cb->onSaveInstanceState = onSaveState;
  g_glueInputCreated = cb->onInputQueueCreated; g_glueInputDestroyed = cb->onInputQueueDestroyed;
  cb->onInputQueueCreated = onInputCreated; cb->onInputQueueDestroyed = onInputDestroyed;
}
#endif
