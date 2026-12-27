#pragma once
// The host thread's run loop: cross-thread task posting, timers, a monotonic
// clock. The browser's "main thread" scheduler without the DOM. One instance,
// owned by Host; everything JS-visible runs through it.
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

namespace host {

using Task = std::function<void()>;

class Loop {
 public:
  Loop();
  // Monotonic milliseconds since loop creation, with sub-ms fraction (performance.now source).
  double now() const;
  // Thread-safe. Runs on the loop thread during the next drain.
  void post(Task t);
  // Loop-thread only. HTML's timer clamp: a timer set from inside a timer callback nested more than 5 deep (and
  // every repeat of an interval past its 5th) waits at least 4 ms.
  uint32_t setTimer(double delayMs, bool repeat, Task t);
  void clearTimer(uint32_t id);
  // Runs every due task and timer once. Returns ms until the next timer (or -1 if none). With `stop`: once it is set,
  // the rest of this pass is dropped unrun (a worker that terminate() or close() ends finishes no more of its turn).
  //
  // With `budgetMs > 0` (an XR frame's pass, host.json js.taskBudgetMs) the pass stops after about that long and
  // returns 0; what it did not reach waits for the next pass, in order:
  //  - tasks run first, in the order they were posted. When a timer is already due they stop at half the budget:
  //    the other half is the timers', and stays theirs when a task overran (due timers run until the budget is
  //    spent and they have had half of it): a loaded task queue cannot starve them. What the timers leave of the
  //    budget goes back to the tasks.
  //  - the first task and the first due timer of a pass always run, whatever they cost and whatever the budget.
  //  - a task posted `maxDeferMs` ago, and a timer that much past due, runs regardless of the budget: under more
  //    load than the budget carries, the queue settles at that delay instead of growing without bound.
  // Holding tasks back allocates nothing and moves nothing under the lock that post() takes.
  static constexpr double kMaxDeferMs = 250.0;
  double runOnce(const std::atomic<bool>* stop = nullptr, double budgetMs = 0.0, double maxDeferMs = kMaxDeferMs);
  // ms until the nearest timer fires, -1 if none.
  double nextDeadline() const;
  bool hasPendingTasks();  // loop-thread only: posted and not run yet, those a budget held back included
  size_t timerCount() const { return heap_.size(); }
  // Loop-thread only. Drops every posted task and timer unrun. A host shutting down calls it before the JS engine
  // goes: a page's pending callbacks hold handles into the engine, and releasing them after it is gone crashes.
  void clear();

 private:
  // A binary min-heap on (due, seq): the earliest first, timers due at the same time in the order they were set.
  // nesting: the timer nesting level its callback runs at (HTML 8.6.1).
  struct Timer { double due; uint64_t seq; uint32_t id; uint32_t nesting; double period; bool repeat; Task fn; };
  static bool before(const Timer& a, const Timer& b) { return a.due < b.due || (a.due == b.due && a.seq < b.seq); }
  void siftUp(size_t i);
  void siftDown(size_t i);
  void removeAt(size_t i);
  // A posted task and when it was posted (the budget's age limit reads it).
  struct Posted { Task fn; double at; };
  void takePosted();
  // Runs this pass's tasks (up to index `end`) until `untilMs` of the budget is gone; false once `stop` is set.
  bool runTasks(const std::atomic<bool>* stop, size_t end, double t0, double untilMs, double maxDeferMs, bool& ran);
  double start_;
  std::mutex mu_;
  std::vector<Posted> posted_;   // under mu_: what other threads (and tasks themselves) post
  // Loop-thread only. pending_[head_..] are the tasks taken from posted_ and not run yet: one pass's worth, plus
  // whatever a budget held back. inbox_ is the empty vector posted_ is swapped with, so the three keep their
  // storage from pass to pass.
  std::vector<Posted> pending_, inbox_;
  size_t head_ = 0;
  int depth_ = 0;  // runOnce calls on the stack (a task that pumps the loop again)
  std::vector<Timer> heap_;
  uint64_t seq_ = 0;
  uint32_t nextId_ = 1;
  uint32_t nesting_ = 0;  // the running timer callback's nesting level; 0 outside one
};

}  // namespace host
