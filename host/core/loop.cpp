#include "core/loop.h"
#include <algorithm>
#include <chrono>
#include <utility>

namespace host {

static double monoMs() {
  using namespace std::chrono;
  return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

Loop::Loop() : start_(monoMs()) {}
double Loop::now() const { return monoMs() - start_; }

void Loop::post(Task t) { const double at = now(); std::lock_guard<std::mutex> g(mu_); posted_.push_back({std::move(t), at}); }

bool Loop::hasPendingTasks() { if (head_ < pending_.size()) return true; std::lock_guard<std::mutex> g(mu_); return !posted_.empty(); }

void Loop::siftUp(size_t i) {
  while (i > 0) { const size_t p = (i - 1) / 2; if (!before(heap_[i], heap_[p])) break; std::swap(heap_[i], heap_[p]); i = p; }
}
void Loop::siftDown(size_t i) {
  const size_t n = heap_.size();
  for (;;) {
    const size_t l = 2 * i + 1, r = l + 1; size_t m = i;
    if (l < n && before(heap_[l], heap_[m])) m = l;
    if (r < n && before(heap_[r], heap_[m])) m = r;
    if (m == i) return;
    std::swap(heap_[i], heap_[m]); i = m;
  }
}
void Loop::removeAt(size_t i) {
  if (i + 1 != heap_.size()) heap_[i] = std::move(heap_.back());
  heap_.pop_back();
  if (i < heap_.size()) { siftDown(i); siftUp(i); }
}

uint32_t Loop::setTimer(double delayMs, bool repeat, Task t) {
  if (!(delayMs >= 0)) delayMs = 0;  // negative and NaN
  const uint32_t level = nesting_;  // the timer task this is set from, if any (HTML: 0 outside one)
  const double d = level > 5 && delayMs < 4 ? 4 : delayMs;
  const uint32_t id = nextId_++; if (nextId_ == 0) nextId_ = 1;  // 0 is "no timer" to the page
  heap_.push_back({now() + d, seq_++, id, level + 1, delayMs, repeat, std::move(t)});
  siftUp(heap_.size() - 1);
  return id;
}

void Loop::clear() {
  std::vector<Posted> posted, pending;
  { std::lock_guard<std::mutex> lock(mu_); posted.swap(posted_); }
  pending.swap(pending_); head_ = 0;
  std::vector<Timer> timers; timers.swap(heap_);
}  // all three go here, outside the lock: a task's destructor may post

void Loop::clearTimer(uint32_t id) {
  for (size_t i = 0; i < heap_.size(); ++i) if (heap_[i].id == id) { removeAt(i); return; }
}

double Loop::nextDeadline() const { return heap_.empty() ? -1 : std::max(0.0, heap_[0].due - now()); }

// Moves what was posted since the last pass behind the tasks still pending. The lock is held for one swap only;
// the vectors keep their storage, so a pass allocates nothing once they have grown to the load.
void Loop::takePosted() {
  { std::lock_guard<std::mutex> g(mu_); inbox_.swap(posted_); }
  if (depth_ == 1) {  // not under a nested pass: the outer one indexes pending_
    if (head_ == pending_.size()) { pending_.clear(); head_ = 0; }
    else if (head_ >= 64 && head_ * 2 >= pending_.size()) { pending_.erase(pending_.begin(), pending_.begin() + (std::ptrdiff_t)head_); head_ = 0; }
  }
  if (pending_.empty()) { pending_.swap(inbox_); return; }
  for (auto& p : inbox_) pending_.push_back(std::move(p));
  inbox_.clear();
}

bool Loop::runTasks(const std::atomic<bool>* stop, size_t end, double t0, double untilMs, double maxDeferMs, bool& ran) {
  while (head_ < end && head_ < pending_.size()) {
    if (stop && *stop) {  // the rest of this pass is dropped unrun
      const size_t to = std::min(end, pending_.size());
      while (head_ < to) pending_[head_++].fn = nullptr;
      return false;
    }
    if (untilMs > 0.0 && ran) { const double n = now(); if (n - t0 >= untilMs && n - pending_[head_].at < maxDeferMs) break; }
    // Moved out and counted as run before it is called: a task that pumps the loop again re-enters runOnce, which
    // must go on behind this one (it once re-ran the same task recursively: 459 workers spawned by one bridge eval,
    // then a stack overflow, when eval awaited promises that way; it waits on them from the loop now,
    // js/bridge.cpp, and nothing nests, but a nested pass stays safe), and may grow pending_.
    Task t = std::move(pending_[head_].fn); ++head_;
    t();
    ran = true;
  }
  return true;
}

double Loop::runOnce(const std::atomic<bool>* stop, double budgetMs, double maxDeferMs) {
  struct Depth { int& d; explicit Depth(int& v) : d(v) { ++d; } ~Depth() { --d; } } depth(depth_);
  takePosted();
  // This pass's tasks: those posted before it began. One posted from a task or a timer waits for the next pass.
  const size_t end = pending_.size();
  const bool budget = budgetMs > 0.0;
  const double t0 = budget ? now() : 0.0;
  const bool timerDue = budget && !heap_.empty() && heap_[0].due <= t0;
  bool ranTask = false;
  if (!runTasks(stop, end, t0, timerDue ? budgetMs * 0.5 : budgetMs, maxDeferMs, ranTask)) return nextDeadline();
  // Timers due now, earliest first. Only those set before this pass: a callback that sets a 0 ms timer does not
  // run it in the same pass (seq is handed out in order, so the first newer one at the top ends the pass).
  const double n = now();
  const uint64_t limit = seq_;
  bool ranTimer = false, timersLeft = false;
  while (!heap_.empty() && heap_[0].due <= n && heap_[0].seq < limit && !(stop && *stop)) {
    // Past the budget the rest wait, once the timers have had their half of it (the tasks may have overrun theirs).
    if (budget && ranTimer) { const double c = now(); if (c - t0 >= budgetMs && c - n >= budgetMs * 0.5 && c - heap_[0].due < maxDeferMs) { timersLeft = true; break; } }
    Timer& t = heap_[0];
    const uint32_t level = t.nesting;
    Task fn;
    if (t.repeat) {
      // An interval is set again from inside its own task: it goes one level deeper each time (HTML).
      fn = t.fn;  // copy: the callback may clear the interval or set timers (heap_ moves)
      const double d = std::max(1.0, t.nesting > 5 && t.period < 4 ? 4.0 : t.period);
      t.due = std::max(n, t.due) + d; t.seq = seq_++; t.nesting = level + 1;
      siftDown(0);
    } else {
      fn = std::move(t.fn);
      removeAt(0);
    }
    const uint32_t outer = nesting_; nesting_ = level;
    fn();
    nesting_ = outer;
    ranTimer = true;
  }
  if (!budget) return nextDeadline();
  // What the timers left of the budget goes back to the tasks (none past it, but for those waiting too long).
  if (!timersLeft && !runTasks(stop, end, t0, budgetMs, maxDeferMs, ranTask)) return nextDeadline();
  return (timersLeft || (head_ < end && head_ < pending_.size())) ? 0.0 : nextDeadline();
}

}  // namespace host
