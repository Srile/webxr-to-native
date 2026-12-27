#undef NDEBUG  // the checks are asserts: they must run in the Release build CI makes too
#include "core/loop.h"
#include <cassert>
#include <atomic>
#include <chrono>
#include <memory>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <functional>
#include <thread>
#include <vector>

// Counts heap allocations while g_counting is set (the budgeted pass must make none).
static std::atomic<long> g_allocs{0};
static std::atomic<bool> g_counting{false};
void* operator new(std::size_t n) { if (g_counting) ++g_allocs; void* p = std::malloc(n ? n : 1); if (!p) std::abort(); return p; }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

// Busy for `ms` on the loop's own clock: a loaded machine makes it longer, never shorter.
static void spin(host::Loop& loop, double ms) { const double t0 = loop.now(); while (loop.now() - t0 < ms) {} }

static void drain(host::Loop& loop, int maxSpins = 100000) {
  int spins = 0;
  while ((loop.timerCount() > 0 || loop.hasPendingTasks()) && spins++ < maxSpins) {
    const double d = loop.runOnce();
    if (d > 0) std::this_thread::sleep_for(std::chrono::microseconds((int)(d * 1000)));
  }
}

int main() {
  {  // tasks first, posts from another thread, due order, a repeating timer cleared before it fires
    host::Loop loop; std::vector<int> order;
    loop.post([&] { order.push_back(1); });
    uint32_t rep = loop.setTimer(5, true, [&] { order.push_back(3); });
    loop.setTimer(1, false, [&] { order.push_back(2); loop.clearTimer(rep); });
    std::thread t([&] { loop.post([&] { order.push_back(10); }); }); t.join();
    drain(loop);
    assert(order.size() >= 3); assert(order[0] == 1 && order[1] == 10); assert(order[2] == 2);
    for (int v : order) assert(v != 3);
  }
  {  // equal due times run in the order they were set (FIFO), earlier deadlines first
    host::Loop loop; std::vector<int> order;
    loop.setTimer(3, false, [&] { order.push_back(9); });
    for (int i = 0; i < 50; ++i) loop.setTimer(0, false, [&order, i] { order.push_back(i); });
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    loop.runOnce();
    assert(order.size() == 50); for (int i = 0; i < 50; ++i) assert(order[i] == i);
    drain(loop); assert(order.back() == 9);
  }
  {  // a 0 ms timer set from a timer callback runs in a later pass, not this one
    host::Loop loop; int a = 0, b = 0;
    loop.setTimer(0, false, [&] { a++; loop.setTimer(0, false, [&] { b++; }); });
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    loop.runOnce(); assert(a == 1 && b == 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    loop.runOnce(); assert(b == 1);
  }
  {  // clearing from the middle of the heap keeps the rest in order
    host::Loop loop; std::vector<int> order; std::vector<uint32_t> ids;
    for (int i = 0; i < 20; ++i) ids.push_back(loop.setTimer(20 - i, false, [&order, i] { order.push_back(i); }));
    for (int i = 0; i < 20; i += 3) loop.clearTimer(ids[i]);
    loop.clearTimer(0); loop.clearTimer(123456);  // unknown ids: nothing
    drain(loop);
    std::vector<int> want; for (int i = 19; i >= 0; --i) if (i % 3) want.push_back(i);
    assert(order == want);
  }
  {  // HTML's clamp: a chain of 0 ms timers, each set from the last, waits 4 ms once the nesting level passes 5
    // (read off the deadline the loop reports right after each setTimer, so a loaded machine cannot fail it)
    host::Loop loop; std::vector<double> wait; std::function<void()> step;
    step = [&] { if (wait.size() < 12) { loop.setTimer(0, false, step); wait.push_back(loop.nextDeadline()); } };
    loop.setTimer(0, false, step); wait.push_back(loop.nextDeadline());
    drain(loop);
    assert(wait.size() == 12);
    // set at levels 0..5: no clamp; from the 7th setTimer (set by the callback at level 6) on: 4 ms
    for (size_t i = 0; i < wait.size(); ++i) { if (i < 6) assert(wait[i] < 1); else assert(wait[i] > 3.5 && wait[i] <= 4); }
  }
  {  // an interval clamps after five repeats; outside a timer the clamp never applies
    host::Loop loop; std::vector<double> wait; uint32_t id = 0;
    id = loop.setTimer(0, true, [&] { wait.push_back(loop.nextDeadline()); if (wait.size() == 10) loop.clearTimer(id); });
    drain(loop);
    assert(wait.size() == 10);
    for (size_t i = 0; i < wait.size() - 1; ++i) { if (i < 5) assert(wait[i] <= 1); else assert(wait[i] > 3.5 && wait[i] <= 4); }
    loop.setTimer(0, false, [] {}); assert(loop.nextDeadline() < 1);
  }
  {  // many timers: the heap stays ordered
    host::Loop loop; double last = -1; int n = 0; bool ordered = true;
    for (int i = 0; i < 5000; ++i) { const double due = loop.now() + (i * 7919) % 30; loop.setTimer(due - loop.now(), false, [&, due] { if (due < last - 0.05) ordered = false; last = due; n++; }); }
    drain(loop); assert(n == 5000 && ordered);
  }
  // clear() drops every pending task and timer unrun, releasing what they hold (a shutting-down host's JS handles).
  { host::Loop l; auto held = std::make_shared<int>(7); std::weak_ptr<int> w = held; bool ran = false;
    l.post([held, &ran] { ran = true; }); l.setTimer(1000, false, [held, &ran] { ran = true; }); l.setTimer(1, true, [held, &ran] { ran = true; });
    held.reset(); assert(!w.expired());
    l.clear();
    assert(w.expired() && l.timerCount() == 0 && !l.hasPendingTasks());
    l.runOnce(); assert(!ran); }
  {  // runOnce(stop): once the flag is set, the rest of the pass is dropped unrun (a worker ending mid-turn)
    host::Loop loop; std::atomic<bool> stop{false}; int ran = 0;
    loop.post([&] { ++ran; stop = true; }); loop.post([&] { ++ran; }); loop.setTimer(0, false, [&] { ++ran; });
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    loop.runOnce(&stop); assert(ran == 1);
  }
  {  // a task posted from a task waits for the next pass; a task that pumps the loop again runs nothing twice
    host::Loop loop; std::vector<int> order;
    loop.post([&] { order.push_back(1); loop.post([&] { order.push_back(4); }); });
    loop.post([&] { order.push_back(2); loop.runOnce(); order.push_back(-2); });
    loop.post([&] { order.push_back(3); });
    loop.runOnce();
    assert((order == std::vector<int>{1, 2, 3, 4, -2}));  // the nested pass went on behind the task that made it
    assert(!loop.hasPendingTasks());
  }
  // ---- a pass with a budget (host.json js.taskBudgetMs: an XR frame's pass) ----
  {  // tasks past the budget wait for the next pass, in the order posted, with those posted meanwhile behind them
    host::Loop loop; std::vector<int> order;
    loop.post([&] { order.push_back(1); spin(loop, 5); loop.post([&] { order.push_back(3); }); });
    loop.post([&] { order.push_back(2); });
    const double d = loop.runOnce(nullptr, 2.0);
    assert(d == 0.0 && order.size() == 1 && order[0] == 1 && loop.hasPendingTasks());
    loop.runOnce();  // no budget (flat mode, the session over): everything that waited runs
    assert((order == std::vector<int>{1, 2, 3}) && !loop.hasPendingTasks());
  }
  {  // a loaded task queue does not starve timers: an interval fires in every pass, and tasks keep their share
    host::Loop loop; int tasks = 0, ticks = 0; std::vector<int> order;
    for (int i = 0; i < 40; ++i) loop.post([&, i] { order.push_back(i); ++tasks; spin(loop, 1); });
    const uint32_t id = loop.setTimer(1, true, [&] { ++ticks; });
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    int passes = 0;
    while (tasks < 40) {
      const int t0 = tasks, k0 = ticks;
      const double d = loop.runOnce(nullptr, 4.0);
      ++passes;
      assert(ticks == k0 + 1);                       // the timer ran in this pass
      assert(tasks > t0 && tasks - t0 <= 5);         // at least one task, at most the budget's worth (1 ms each)
      assert(tasks == 40 || d == 0.0);               // more waiting: the caller must not sleep
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    assert(passes >= 8);
    for (int i = 0; i < 40; ++i) assert(order[i] == i);
    loop.clearTimer(id);
  }
  {  // one task longer than the whole budget in every pass: the due timers still run, each pass (the pull request
     // returned before the timers here, and a setTimeout never fired while a worker's messages cost 4 ms a frame)
    host::Loop loop; int tasks = 0, ticks = 0, once = 0;
    for (int i = 0; i < 6; ++i) loop.post([&] { ++tasks; spin(loop, 6); });
    loop.setTimer(0, true, [&] { ++ticks; });
    for (int i = 0; i < 3; ++i) loop.setTimer(0, false, [&] { ++once; });
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    for (int pass = 1; pass <= 6; ++pass) {
      loop.runOnce(nullptr, 4.0);
      assert(tasks == pass && ticks == pass && once == 3);
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  }
  {  // timers past their share wait too, earliest first, and the first one due always runs
    host::Loop loop; std::vector<int> order;
    for (int i = 0; i < 12; ++i) loop.setTimer(0, false, [&, i] { order.push_back(i); spin(loop, 1); });
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    const double d = loop.runOnce(nullptr, 2.0);
    assert(d == 0.0 && !order.empty() && order.size() <= 3);
    while (loop.timerCount()) { const size_t n = order.size(); loop.runOnce(nullptr, 2.0); assert(order.size() > n && order.size() - n <= 3); }
    for (int i = 0; i < 12; ++i) assert(order[i] == i);
  }
  {  // the backlog is bounded by age: a task posted maxDeferMs ago, and a timer that long past due, runs whatever
     // the budget says, so a queue fed faster than the budget drains settles at that delay
    host::Loop loop; int tasks = 0, timers = 0;
    for (int i = 0; i < 30; ++i) loop.post([&] { ++tasks; spin(loop, 1); });
    for (int i = 0; i < 30; ++i) loop.setTimer(0, false, [&] { ++timers; spin(loop, 1); });
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    loop.runOnce(nullptr, 2.0, 20.0);
    assert(tasks >= 1 && tasks <= 3 && timers >= 1 && timers <= 3);
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    loop.post([&] { ++tasks; });  // a fresh one behind the old ones: not owed a place in this pass
    loop.runOnce(nullptr, 2.0, 20.0);
    assert(tasks >= 30 && timers == 30);
    loop.runOnce(nullptr, 2.0, 20.0);
    assert(tasks == 31 && !loop.hasPendingTasks());
  }
  {  // another thread posts while budgeted passes hold tasks back: every task runs once, in the order posted
    host::Loop loop; std::vector<int> order; const int kN = 20000; std::atomic<int> posted{0};
    std::thread producer([&] { for (int i = 0; i < kN; ++i) { loop.post([&loop, &order, i] { order.push_back(i); spin(loop, 0.01); }); ++posted; if (i % 500 == 499) std::this_thread::sleep_for(std::chrono::microseconds(200)); } });
    while (posted < 500) std::this_thread::yield();  // the first pass finds more than its budget carries
    int deferred = 0;
    while ((int)order.size() < kN) { if (loop.runOnce(nullptr, 0.02) == 0.0) ++deferred; }
    producer.join();
    assert(deferred > 0);
    for (int i = 0; i < kN; ++i) assert(order[i] == i);
    assert(!loop.hasPendingTasks());
  }
  {  // holding tasks back allocates nothing per pass: a backlog carried over hundreds of budgeted passes, more
     // posted all the while. The queue's storage may still double as the backlog grows (a few times, not per pass).
    host::Loop loop; long ran = 0, posted = 0; uint32_t id = loop.setTimer(1, true, [&] { ++ran; });
    auto burst = [&] { for (int i = 0; i < 200; ++i) loop.post([&] { ++ran; spin(loop, 0.05); }); posted += 200; };
    for (int i = 0; i < 30; ++i) { burst(); loop.runOnce(nullptr, 1.0, 1e9); }  // warm-up: a backlog of thousands
    assert(loop.hasPendingTasks());
    long inPasses = 0; int deferred = 0;
    for (int i = 0; i < 300; ++i) {
      if (i % 12 == 0) burst();  // about what a 1 ms pass drains
      const long a0 = g_allocs.load(); g_counting = true;
      if (loop.runOnce(nullptr, 1.0, 1e9) == 0.0) ++deferred;  // no age limit here: it would run the backlog off
      g_counting = false; inPasses += g_allocs.load() - a0;
    }
    if (!(deferred == 300 && inPasses <= 4)) fprintf(stderr, "deferred %d, allocations in passes %ld\n", deferred, inPasses);
    assert(deferred == 300 && inPasses <= 4);
    loop.clearTimer(id);
    while (loop.hasPendingTasks()) loop.runOnce(nullptr, 1.0);
    assert(ran >= posted);
  }
  {  // stop under a budget drops the rest of the pass; clear() drops what a budget held back and releases it
    host::Loop loop; std::atomic<bool> stop{false}; int ran = 0;
    auto held = std::make_shared<int>(1); std::weak_ptr<int> w = held;
    loop.post([&] { ++ran; spin(loop, 3); });
    loop.post([&, held] { ++ran; });
    held.reset();
    loop.runOnce(nullptr, 1.0);
    assert(ran == 1 && loop.hasPendingTasks() && !w.expired());
    loop.clear();
    assert(w.expired() && !loop.hasPendingTasks());
    loop.post([&] { ++ran; stop = true; }); loop.post([&] { ++ran; });
    loop.runOnce(&stop, 1.0);
    assert(ran == 2 && !loop.hasPendingTasks());
  }
  puts("loop_test ok"); return 0;
}
