#pragma once
#include <chrono>
#include <stdexcept>

namespace hs {
class ReadBudgetExceeded : public std::runtime_error {
 public:
  ReadBudgetExceeded() : std::runtime_error("This view took too long to prepare. Open a smaller file or narrow the selection.") {}
};

// Cooperative deadline for browser reads. CLI operations and writes have no
// deadline. The previous deadline is restored even when a read throws.
class ReadBudget {
 public:
  explicit ReadBudget(std::chrono::milliseconds duration) : previous_(deadline_) {
    if (duration.count() > 0) deadline_ = std::chrono::steady_clock::now() + duration;
  }
  ~ReadBudget() { deadline_ = previous_; }
  ReadBudget(const ReadBudget&) = delete;
  ReadBudget& operator=(const ReadBudget&) = delete;
  static bool active() { return deadline_ != Clock::time_point::max(); }
  static void check() {
    if (deadline_ != Clock::time_point::max() && Clock::now() >= deadline_)
      throw ReadBudgetExceeded();
  }
 private:
  using Clock = std::chrono::steady_clock;
  Clock::time_point previous_;
  inline static thread_local Clock::time_point deadline_ = Clock::time_point::max();
};
}  // namespace hs
