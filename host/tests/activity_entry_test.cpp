// With host.json android.nonBlockingLifecycle Android's UI thread is not held for the host thread's page work.
// Built with the NDK's own native_app_glue (android_native_app_glue.c, compiled in) and the Quest activity entry
// (android/quest_entry.cpp) for this machine (host/CMakeLists.txt HOST_TESTS: the NDK's android/ headers, no
// Android); libandroid symbols (looper, input queue, configuration, ANativeWindow refcounting, the activity's finish)
// are stubbed below. The "host thread" is the glue's app thread running android_main here: it reads its command pipe
// except while a simulated "page pass" keeps it busy.
//   1. Stock glue alone: onStart, onResume, a new window, a new input queue, onNativeWindowDestroyed, and onDestroy
//      each hold the UI thread for the whole pass.
//   2. Quest entry: the lifecycle callbacks and a new window return at once during a long pass. A destroyed window
//      the host thread holds is waited for, as the stock glue does, while the host thread polls (it is released when
//      the callback returns), but only for the bound during a long pass: ANativeWindow_acquire then keeps it alive
//      until the host thread unbinds its surface and releases it (refcount drops to 0 with no leak).
//   3. A window destroyed or replaced before the host took it: never bound, not waited for, refcount drops to 0.
//   4. Key input is finished on the UI thread, unhandled, and never reaches the host thread; duplicate input queue
//      replacement detaches the old queue cleanly and ALooper_forThread() == nullptr recovers via ALooper_prepare(0).
//   5. What the host reads of the activity are copies that outlive it; finishing the activity reaches Android before
//      onDestroy and never after.
//   6. onPause asks the host thread for the saves. onDestroy sets destroying(), asks again, and waits for the host
//      thread to end, but during a long pass only for its bound (and not the grace on top once the saves are
//      written). The commands queued before it still reach the host thread, in order. The stop timer starts on the
//      UI thread, asks a host thread still in a pass for the saves again and ends once they are written, gives one
//      already in its teardown the grace, does not ask one whose teardown has written them, and starts only once.
#include <android/asset_manager_jni.h>
#include <android/input.h>
#include <android/looper.h>
#include <android/native_activity.h>
#include <android/native_window.h>
#include <android_native_app_glue.h>
#include <poll.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "android/quest_entry.h"
extern "C" void webxrhost_onCreateQuest(ANativeActivity* activity, void* savedState, size_t savedStateSize);

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "activity_entry_test: FAILED %s (line %d)\n", #x, __LINE__); exit(1); } } while (0)

namespace {
using Clock = std::chrono::steady_clock;
long long nowMs() { return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count(); }
thread_local bool t_ui = false;
char g_uiLooperByte, g_appLooperByte, g_config[64];
ALooper* const kUiLooper = (ALooper*)&g_uiLooperByte;

std::mutex g_winMu;
std::map<ANativeWindow*, int> g_winRefs;
bool g_useQuestWindow = false;

ANativeWindow* window(int n) { static char w[16]; return (ANativeWindow*)&w[n]; }
int winRefs(ANativeWindow* w) { std::lock_guard<std::mutex> l(g_winMu); auto it = g_winRefs.find(w); return it == g_winRefs.end() ? 0 : it->second; }
ANativeWindow* androidCreateWindow(int n) {
  ANativeWindow* w = window(n);
  std::lock_guard<std::mutex> l(g_winMu);
  g_winRefs[w] = 1;
  return w;
}
void androidReleaseWindow(ANativeWindow* w) { ANativeWindow_release(w); }

std::atomic<long long> g_busyUntil{0};
std::mutex g_mu;
std::vector<std::pair<int32_t, ANativeWindow*>> g_seen;
ANativeWindow* g_boundWindow = nullptr;
bool g_unbindSawAliveWindow = true;
void busy(int ms) { g_busyUntil = nowMs() + ms + 20; std::this_thread::sleep_for(std::chrono::milliseconds(20)); }
std::vector<std::pair<int32_t, ANativeWindow*>> seen() { std::lock_guard<std::mutex> l(g_mu); return g_seen; }
void clearSeen() { std::lock_guard<std::mutex> l(g_mu); g_seen.clear(); }
bool waitSeen(size_t n, int ms = 3000) { const long long end = nowMs() + ms; while (nowMs() < end) { if (seen().size() >= n) return true; std::this_thread::sleep_for(std::chrono::milliseconds(2)); } return false; }
template <class F> long long timed(F&& f) { const long long t0 = nowMs(); f(); return nowMs() - t0; }

std::atomic<int> g_flushAsked{0};
bool g_flushAnswers = true;
// As the host's: the request is queued for the host thread, which answers from there a moment later.
bool onFlushAsked(void*) {
  g_flushAsked.fetch_add(1);
  if (g_flushAnswers) std::thread([] { std::this_thread::sleep_for(std::chrono::milliseconds(5)); host::quest::savesFlushed(false); }).detach();
  return true;
}
std::vector<ANativeActivity*> g_finishCalls;
std::atomic<int> g_stopFired{0};
std::atomic<long long> g_stopFiredAt{0};
void onStopTimeout() { g_stopFiredAt.store(nowMs(), std::memory_order_release); g_stopFired.fetch_add(1, std::memory_order_acq_rel); }

struct FakeQueue { std::vector<std::pair<AInputEvent*, int>> events; size_t next = 0; };
FakeQueue g_queue;
ALooper* g_attachedLooper = nullptr; int g_attachedIdent = 0; ALooper_callbackFunc g_attachedCb = nullptr; void* g_attachedData = nullptr;
bool g_attachedOnUi = false; int g_detached = 0;
std::vector<AInputQueue*> g_detachedQueues;
bool g_uiHasLooper = true; int g_uiLooperPrepared = 0; int g_uiLooperPrepareOpts = -1;
std::vector<std::pair<AInputEvent*, int>> g_finished;
bool g_finishedOnUi = true;
}  // namespace

extern "C" {
int __android_log_print(int, const char*, const char*, ...) { return 0; }
void ANativeActivity_finish(ANativeActivity* a) { g_finishCalls.push_back(a); }
AAssetManager* AAssetManager_fromJava(JNIEnv*, jobject) { return nullptr; }
void ANativeWindow_acquire(ANativeWindow* w) {
  std::lock_guard<std::mutex> l(g_winMu);
  auto it = g_winRefs.find(w);
  CHECK(it != g_winRefs.end() && it->second > 0);
  ++it->second;
}
void ANativeWindow_release(ANativeWindow* w) {
  std::lock_guard<std::mutex> l(g_winMu);
  auto it = g_winRefs.find(w);
  CHECK(it != g_winRefs.end() && it->second > 0);
  --it->second;
}
AConfiguration* AConfiguration_new() { return (AConfiguration*)g_config; }
void AConfiguration_delete(AConfiguration*) {}
void AConfiguration_fromAssetManager(AConfiguration*, AAssetManager*) {}
void AConfiguration_getLanguage(AConfiguration*, char* out) { out[0] = 'e'; out[1] = 'n'; }
void AConfiguration_getCountry(AConfiguration*, char* out) { out[0] = 'U'; out[1] = 'S'; }
#define ZERO(fn) int32_t fn(AConfiguration*) { return 0; }
ZERO(AConfiguration_getMcc) ZERO(AConfiguration_getMnc) ZERO(AConfiguration_getOrientation) ZERO(AConfiguration_getTouchscreen)
ZERO(AConfiguration_getDensity) ZERO(AConfiguration_getKeyboard) ZERO(AConfiguration_getNavigation) ZERO(AConfiguration_getKeysHidden)
ZERO(AConfiguration_getNavHidden) ZERO(AConfiguration_getSdkVersion) ZERO(AConfiguration_getScreenSize) ZERO(AConfiguration_getScreenLong)
ZERO(AConfiguration_getUiModeType) ZERO(AConfiguration_getUiModeNight)
#undef ZERO
ALooper* ALooper_prepare(int opts) {
  if (t_ui) {
    ++g_uiLooperPrepared;
    g_uiLooperPrepareOpts = opts;
    g_uiHasLooper = true;
    return kUiLooper;
  }
  return (ALooper*)&g_appLooperByte;
}
int ALooper_addFd(ALooper*, int, int, int, ALooper_callbackFunc, void*) { return 1; }
ALooper* ALooper_forThread() {
  if (!t_ui) return (ALooper*)&g_appLooperByte;
  return g_uiHasLooper ? kUiLooper : nullptr;
}
void AInputQueue_attachLooper(AInputQueue*, ALooper* looper, int ident, ALooper_callbackFunc cb, void* data) {
  g_attachedLooper = looper; g_attachedIdent = ident; g_attachedCb = cb; g_attachedData = data; g_attachedOnUi = t_ui;
}
void AInputQueue_detachLooper(AInputQueue* q) { ++g_detached; g_detachedQueues.push_back(q); }
int32_t AInputQueue_getEvent(AInputQueue*, AInputEvent** out) {
  if (g_queue.next >= g_queue.events.size()) return -11;
  *out = g_queue.events[g_queue.next].first; return 0;
}
int32_t AInputQueue_preDispatchEvent(AInputQueue*, AInputEvent*) { return g_queue.events[g_queue.next++].second; }
void AInputQueue_finishEvent(AInputQueue*, AInputEvent* e, int handled) {
  g_finished.push_back({e, handled}); if (!t_ui) g_finishedOnUi = false;
}
int32_t AInputEvent_getType(const AInputEvent*) { return AINPUT_EVENT_TYPE_KEY; }

void android_main(android_app* app) {
  app->onAppCmd = [](android_app* a, int32_t cmd) {
    ANativeWindow* reported = a->window;
    if (g_useQuestWindow) {
      if (cmd == APP_CMD_INIT_WINDOW) {
        ANativeWindow* w = host::quest::takeWindow(a);
        if (g_boundWindow && g_boundWindow != w) {
          if (winRefs(g_boundWindow) <= 0) g_unbindSawAliveWindow = false;
          host::quest::releaseWindow(a, g_boundWindow);
          g_boundWindow = nullptr;
        }
        if (w) {
          if (g_boundWindow == w) ANativeWindow_release(w);
          else g_boundWindow = w;
        }
        reported = w;
      } else if (cmd == APP_CMD_TERM_WINDOW) {
        if (g_boundWindow && winRefs(g_boundWindow) <= 0) g_unbindSawAliveWindow = false;
        ANativeWindow* const bound = g_boundWindow; g_boundWindow = nullptr;
        host::quest::releaseWindow(a, bound);
        reported = nullptr;
      }
    }
    std::lock_guard<std::mutex> l(g_mu);
    g_seen.push_back({cmd, reported});
  };
  while (!app->destroyRequested) {
    if (nowMs() < g_busyUntil) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); continue; }
    pollfd p{app->msgread, POLLIN, 0};
    if (poll(&p, 1, 2) > 0 && (p.revents & POLLIN)) app->cmdPollSource.process(app, &app->cmdPollSource);
  }
  host::quest::hostDoneForTest();  // the app's android_main ends the process here
}
}  // extern "C"

namespace {
constexpr int kPass = 400;
constexpr int kAtOnce = 100;
constexpr int kBound = 150;  // onNativeWindowDestroyed's longest wait, here

struct Activity {
  ANativeActivityCallbacks cb{};
  ANativeActivity a{};
  explicit Activity(void (*entry)(ANativeActivity*, void*, size_t), const ANativeActivity* proto = nullptr) {
    if (proto) a = *proto;
    a.callbacks = &cb;
    entry(&a, nullptr, 0);
    CHECK(a.instance != nullptr);
  }
  android_app* app() { return (android_app*)a.instance; }
  void destroy() { cb.onDestroy(&a); }
};
AInputQueue* queueN(int n) { static char q[8]; return (AInputQueue*)&q[n]; }
AInputQueue* queue() { return queueN(0); }

bool waitDestroyed(android_app* app, int ms = 3000) {
  const long long end = nowMs() + ms;
  while (nowMs() < end) {
    pthread_mutex_lock(&app->mutex);
    const int d = app->destroyed;
    pthread_mutex_unlock(&app->mutex);
    if (d) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return false;
}
}  // namespace

int main() {
  t_ui = true;

  // 1. Stock glue alone: UI thread is held for the host thread's whole pass in every blocking callback.
  {
    g_useQuestWindow = false;
    Activity act(ANativeActivity_onCreate);
    ANativeWindow* w1 = androidCreateWindow(1);
    busy(kPass); const long long start = timed([&] { act.cb.onStart(&act.a); });
    busy(kPass); const long long resume = timed([&] { act.cb.onResume(&act.a); });
    busy(kPass); const long long input = timed([&] { act.cb.onInputQueueCreated(&act.a, queue()); });
    busy(kPass); const long long created = timed([&] { act.cb.onNativeWindowCreated(&act.a, w1); });
    busy(kPass); const long long winLost = timed([&] { act.cb.onNativeWindowDestroyed(&act.a, w1); });
    androidReleaseWindow(w1);
    act.cb.onInputQueueDestroyed(&act.a, queue());
    act.cb.onPause(&act.a); act.cb.onStop(&act.a);
    busy(kPass); const long long destroyed = timed([&] { act.destroy(); });
    CHECK(start >= kPass - 150 && resume >= kPass - 150 && input >= kPass - 150 && created >= kPass - 150 && winLost >= kPass - 150 && destroyed >= kPass - 150);
  }
  clearSeen(); g_queue = FakeQueue{}; g_finished.clear(); g_detached = 0; g_detachedQueues.clear(); g_attachedCb = nullptr;
  g_uiHasLooper = true; g_uiLooperPrepared = 0; g_uiLooperPrepareOpts = -1;
  g_boundWindow = nullptr; g_unbindSawAliveWindow = true;

  // 2. Quest entry: the lifecycle and a new window do not wait for the pass.
  g_useQuestWindow = true;
  host::quest::setStopTimerForTest(150, 200, onStopTimeout);
  host::quest::setStopFlush(onFlushAsked, nullptr);
  CHECK(!host::quest::active());
  char filesDir[] = "/data/user/0/test/files";
  ANativeActivity proto{}; proto.vm = (JavaVM*)0x10; proto.assetManager = (AAssetManager*)0x20; proto.internalDataPath = filesDir;
  Activity act(webxrhost_onCreateQuest, &proto);
  CHECK(host::quest::active() && !host::quest::destroying());
  {
    ANativeWindow* w2 = androidCreateWindow(2);
    busy(kPass * 2);
    size_t saved = 7; void* state = (void*)1;
    long long worst = 0;
    auto at = [&](auto f) { const long long ms = timed(f); if (ms > worst) worst = ms; };
    at([&] { act.cb.onStart(&act.a); });
    at([&] { act.cb.onResume(&act.a); });
    at([&] { act.cb.onNativeWindowCreated(&act.a, w2); });
    at([&] { state = act.cb.onSaveInstanceState(&act.a, &saved); });
    at([&] { act.cb.onPause(&act.a); });
    at([&] { act.cb.onStop(&act.a); });
    at([&] { act.cb.onConfigurationChanged(&act.a); });
    at([&] { act.cb.onStart(&act.a); });
    at([&] { act.cb.onResume(&act.a); });
    CHECK(worst < kAtOnce && nowMs() < g_busyUntil);
    CHECK(state == nullptr && saved == 0);
    CHECK(waitSeen(7));
    const auto s = seen();
    const int32_t want[7] = {APP_CMD_START, APP_CMD_RESUME, APP_CMD_INIT_WINDOW, APP_CMD_PAUSE, APP_CMD_STOP, APP_CMD_START, APP_CMD_RESUME};
    CHECK(s.size() == 7);  // and no APP_CMD_CONFIG_CHANGED: the glue's handler would read the activity on the host thread
    for (int i = 0; i < 7; ++i) CHECK(s[i].first == want[i]);
    CHECK(s[2].second == w2);
    CHECK(act.app()->activityState == APP_CMD_RESUME);
    CHECK(winRefs(w2) >= 2);

    // 2a. The host thread holds the window and is in a long pass: the UI thread waits the bound, no longer, and the
    //     window outlives Android's own reference until the host thread has dropped its surface.
    clearSeen();
    host::quest::setWindowWaitForTest(kBound);
    busy(kPass);
    const long long winLost = timed([&] { act.cb.onNativeWindowDestroyed(&act.a, w2); });
    const bool lostDuringPass = nowMs() < g_busyUntil;
    androidReleaseWindow(w2);
    CHECK(winLost >= kBound - 20 && winLost < kBound + kAtOnce && lostDuringPass);
    CHECK(winRefs(w2) >= 1);
    CHECK(waitSeen(1));
    CHECK(seen().size() == 1 && seen()[0].first == APP_CMD_TERM_WINDOW && act.app()->window == nullptr);
    CHECK(g_unbindSawAliveWindow);
    CHECK(winRefs(w2) == 0);

    // 2b. The host thread holds the window and is polling: the callback returns once the window is released (the
    //     stock glue's order), well within the bound.
    clearSeen();
    host::quest::setWindowWaitForTest(3000);
    ANativeWindow* w6 = androidCreateWindow(6);
    act.cb.onNativeWindowCreated(&act.a, w6);
    CHECK(waitSeen(1) && g_boundWindow == w6 && winRefs(w6) == 3);  // Android's, the entry's, the host thread's
    const long long idleLost = timed([&] { act.cb.onNativeWindowDestroyed(&act.a, w6); });
    CHECK(idleLost < kAtOnce);
    CHECK(winRefs(w6) == 1 && g_boundWindow == nullptr && g_unbindSawAliveWindow);
    androidReleaseWindow(w6);
    CHECK(waitSeen(2) && winRefs(w6) == 0);
  }

  // 3. Window destroyed or replaced before the host took it: not waited for, whatever the bound.
  {
    clearSeen();
    ANativeWindow* w3 = androidCreateWindow(3);
    busy(kPass);
    const long long both = timed([&] {
      act.cb.onNativeWindowCreated(&act.a, w3);
      act.cb.onNativeWindowDestroyed(&act.a, w3);
    });
    androidReleaseWindow(w3);
    CHECK(both < kAtOnce && nowMs() < g_busyUntil);
    CHECK(winRefs(w3) >= 1);
    CHECK(waitSeen(2));
    const auto s = seen();
    CHECK(s[0].first == APP_CMD_INIT_WINDOW && s[0].second == nullptr);
    CHECK(s[1].first == APP_CMD_TERM_WINDOW && act.app()->window == nullptr);
    CHECK(winRefs(w3) == 0);

    clearSeen();
    ANativeWindow* w4 = androidCreateWindow(4);
    ANativeWindow* w5 = androidCreateWindow(5);
    busy(kPass);
    const long long burst = timed([&] {
      act.cb.onNativeWindowCreated(&act.a, w4);
      act.cb.onNativeWindowDestroyed(&act.a, w4);
      act.cb.onNativeWindowCreated(&act.a, w5);
    });
    androidReleaseWindow(w4);
    CHECK(burst < kAtOnce && nowMs() < g_busyUntil);
    CHECK(waitSeen(3));
    CHECK(winRefs(w4) == 0);
    CHECK(g_boundWindow == w5 && act.app()->window == w5 && winRefs(w5) >= 2);
    clearSeen();
    act.cb.onNativeWindowDestroyed(&act.a, w5);
    androidReleaseWindow(w5);
    CHECK(waitSeen(1) && winRefs(w5) == 0);
  }

  // 4. Key input on UI thread's looper, replacement detachment, and null-looper recovery.
  {
    clearSeen();
    busy(kPass);
    const long long in = timed([&] { act.cb.onInputQueueCreated(&act.a, queue()); });
    CHECK(in < kAtOnce && nowMs() < g_busyUntil);
    CHECK(g_attachedOnUi && g_attachedLooper == kUiLooper && g_attachedIdent == ALOOPER_POLL_CALLBACK && g_attachedCb && g_attachedData == queue());
    AInputEvent* e1 = (AInputEvent*)0x10; AInputEvent* e2 = (AInputEvent*)0x20; AInputEvent* e3 = (AInputEvent*)0x30;
    g_queue.events = {{e1, 0}, {e2, 1}, {e3, 0}};
    const long long drained = timed([&] { CHECK(g_attachedCb(0, ALOOPER_EVENT_INPUT, g_attachedData) == 1); });
    CHECK(drained < kAtOnce && nowMs() < g_busyUntil);
    CHECK(g_finished.size() == 2 && g_finished[0] == std::make_pair(e1, 0) && g_finished[1] == std::make_pair(e3, 0) && g_finishedOnUi);
    act.cb.onInputQueueDestroyed(&act.a, queue());
    CHECK(g_detached == 1 && g_detachedQueues.size() == 1 && g_detachedQueues[0] == queue());
    std::this_thread::sleep_for(std::chrono::milliseconds(kPass + 100));
    for (const auto& c : seen()) CHECK(c.first != APP_CMD_INPUT_CHANGED);
    CHECK(act.app()->inputQueue == nullptr);

    // 4b. Duplicate onInputQueueCreated replacement + late destroy of superseded queue.
    clearSeen(); g_detached = 0; g_detachedQueues.clear(); g_attachedCb = nullptr; g_attachedData = nullptr;
    AInputQueue* q1 = queueN(1); AInputQueue* q2 = queueN(2);
    busy(kPass);
    const long long replaceMs = timed([&] {
      act.cb.onInputQueueCreated(&act.a, q1);
      act.cb.onInputQueueCreated(&act.a, q2);
    });
    CHECK(replaceMs < kAtOnce && nowMs() < g_busyUntil);
    CHECK(g_detached == 1 && g_detachedQueues.size() == 1 && g_detachedQueues[0] == q1);
    CHECK(g_attachedOnUi && g_attachedLooper == kUiLooper && g_attachedData == q2);
    const long long lateDestroyMs = timed([&] { act.cb.onInputQueueDestroyed(&act.a, q1); });
    CHECK(lateDestroyMs < kAtOnce && nowMs() < g_busyUntil);
    CHECK(g_detached == 1);
    act.cb.onInputQueueDestroyed(&act.a, q2);
    CHECK(g_detached == 2 && g_detachedQueues.size() == 2 && g_detachedQueues[1] == q2);
    std::this_thread::sleep_for(std::chrono::milliseconds(kPass + 100));
    for (const auto& c : seen()) CHECK(c.first != APP_CMD_INPUT_CHANGED);
    CHECK(act.app()->inputQueue == nullptr);

    // 4c. ALooper_forThread() == nullptr -> ALooper_prepare(0) recovery.
    clearSeen(); g_queue = FakeQueue{}; g_finished.clear(); g_detached = 0; g_detachedQueues.clear();
    g_attachedLooper = nullptr; g_attachedCb = nullptr; g_attachedData = nullptr;
    g_uiHasLooper = false; g_uiLooperPrepared = 0; g_uiLooperPrepareOpts = -1;
    AInputQueue* q3 = queueN(3);
    busy(kPass);
    const long long prepMs = timed([&] { act.cb.onInputQueueCreated(&act.a, q3); });
    CHECK(prepMs < kAtOnce && nowMs() < g_busyUntil);
    CHECK(g_uiLooperPrepared == 1 && g_uiLooperPrepareOpts == 0);
    CHECK(g_attachedOnUi && g_attachedLooper == kUiLooper && g_attachedCb && g_attachedData == q3);
    AInputEvent* e4 = (AInputEvent*)0x40;
    g_queue.events = {{e4, 0}};
    CHECK(g_attachedCb(0, ALOOPER_EVENT_INPUT, g_attachedData) == 1);
    CHECK(g_finished.size() == 1 && g_finished[0] == std::make_pair(e4, 0) && g_finishedOnUi);
    act.cb.onInputQueueDestroyed(&act.a, q3);
    CHECK(g_detached == 1 && g_detachedQueues.size() == 1 && g_detachedQueues[0] == q3);
    std::this_thread::sleep_for(std::chrono::milliseconds(kPass + 100));
    for (const auto& c : seen()) CHECK(c.first != APP_CMD_INPUT_CHANGED);
    CHECK(act.app()->inputQueue == nullptr);
  }

  // 5. The host's view of the activity: copies taken in onCreate, and a finish that reaches Android only while the
  //    activity exists.
  {
    act.a.vm = nullptr; act.a.assetManager = nullptr; act.a.internalDataPath = nullptr; filesDir[0] = 'X';
    CHECK(host::quest::javaVm(act.app()) == (JavaVM*)0x10);
    CHECK(host::quest::assetManager(act.app()) == (AAssetManager*)0x20);
    CHECK(host::quest::filesDir(act.app()) && std::string(host::quest::filesDir(act.app())) == "/data/user/0/test/files");
    CHECK(host::quest::activityObject(act.app()) == nullptr);  // no JNIEnv here: no global ref to take
    CHECK(g_finishCalls.empty());
    host::quest::finishActivity(act.app());
    CHECK(g_finishCalls.size() == 1 && g_finishCalls[0] == &act.a);
  }

  // 6. onPause asks the host thread for the saves; onDestroy during a long pass asks again and waits its bound, no
  //    longer; what was queued before it is still delivered, in order; the stop timer starts on the UI thread and
  //    asks the host thread (still in its pass) once more.
  {
    clearSeen();
    g_stopFired.store(0, std::memory_order_release);
    g_stopFiredAt.store(0, std::memory_order_release);
    host::quest::setStopTimerForTest(300, 200, onStopTimeout);
    host::quest::setStopFlush(onFlushAsked, nullptr);
    host::quest::setDestroyWaitForTest(kBound, 300);
    busy(kPass * 2);
    const long long passEnd = g_busyUntil.load();
    const int askedBefore = g_flushAsked.load();
    const long long paused = timed([&] { act.cb.onPause(&act.a); });
    CHECK(paused < kAtOnce && g_flushAsked.load() == askedBefore + 1);
    g_flushAsked.store(0);
    act.cb.onStop(&act.a);
    const long long destroyed = timed([&] { act.destroy(); });
    const bool duringPass = nowMs() < passEnd;
    CHECK(destroyed >= kBound - 20 && destroyed < kBound + kAtOnce && duringPass);  // the bound, and not the grace on top: the answer came
    CHECK(host::quest::destroying());
    CHECK(g_flushAsked.load() == 1);
    host::quest::finishActivity(act.app());  // the ANativeActivity is Android's to delete now: never touched
    CHECK(g_finishCalls.size() == 1);
    const long long waitEnd = nowMs() + 1000;
    while (g_stopFired.load(std::memory_order_acquire) == 0 && nowMs() < waitEnd)
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK(g_stopFired.load(std::memory_order_acquire) == 1);
    CHECK(g_flushAsked.load() == 2);  // asked again (for what was written since), answered at once: no grace waited
    CHECK(g_stopFiredAt.load(std::memory_order_acquire) < passEnd);
    host::quest::armStopTimer();
    CHECK(waitDestroyed(act.app()));
    const auto s = seen();
    CHECK(s.size() == 3 && s[0].first == APP_CMD_PAUSE && s[1].first == APP_CMD_STOP && s[2].first == APP_CMD_DESTROY);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK(g_stopFired.load(std::memory_order_acquire) == 1);

    // A host thread that polls its looper ends inside onDestroy's wait (in the app it ends the process): onDestroy
    // returns with it, and the stop timer does not ask for saves the teardown has written. The test's host thread
    // has gone with the activity above, so its end is played here.
    g_stopFired.store(0);
    host::quest::setStopTimerForTest(150, 100, onStopTimeout);
    host::quest::setStopFlush(onFlushAsked, nullptr);
    host::quest::setDestroyWaitForTest(3000, 300);
    g_flushAnswers = false; g_flushAsked.store(0);
    std::thread hostEnd([] {
      std::this_thread::sleep_for(std::chrono::milliseconds(60));
      host::quest::hostTeardown(); host::quest::savesFlushed(true); host::quest::hostDoneForTest();
    });
    const long long withHost = timed([&] { act.destroy(); });
    hostEnd.join();
    CHECK(withHost >= 60 - 20 && withHost < 60 + kAtOnce);
    const long long timerEnd = nowMs() + 1000;
    while (g_stopFired.load() == 0 && nowMs() < timerEnd) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK(g_stopFired.load() == 1 && g_flushAsked.load() == 1);  // onDestroy's own, before the teardown; none after

    // A host thread that does not answer gets the whole grace; one that has reached its teardown is not asked (it
    // writes the saves itself, first thing) and gets the grace too.
    for (int teardown = 0; teardown < 2; ++teardown) {
      g_stopFired.store(0); g_flushAsked.store(0); g_flushAnswers = false;
      host::quest::setStopTimerForTest(50, 150, onStopTimeout);
      host::quest::setStopFlush(onFlushAsked, nullptr);
      if (teardown) host::quest::hostTeardown();
      const long long t0 = nowMs();
      host::quest::armStopTimer();
      const long long end = nowMs() + 1000;
      while (g_stopFired.load() == 0 && nowMs() < end) std::this_thread::sleep_for(std::chrono::milliseconds(5));
      CHECK(g_stopFired.load() == 1);
      CHECK(g_stopFiredAt.load() - t0 >= 50 + 150 - 20);
      CHECK(g_flushAsked.load() == (teardown ? 0 : 1));
    }
  }

  puts("activity_entry_test: ok");
  return 0;
}
