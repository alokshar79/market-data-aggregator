#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

namespace mda::test {

/// A std::thread that joins in its destructor, so a failed assertion cannot leave a joinable
/// thread behind (which would call std::terminate).
class JoiningThread {
public:
  explicit JoiningThread(std::function<void()> f)
      : thread_(std::move(f)) {}

  JoiningThread(const JoiningThread&) = delete;
  JoiningThread& operator=(const JoiningThread&) = delete;
  JoiningThread(JoiningThread&&) noexcept = default;
  JoiningThread& operator=(JoiningThread&&) = delete;
  ~JoiningThread() { join(); }

  void join() {
    if (thread_.joinable()) {
      thread_.join();
    }
  }

private:
  std::thread thread_;
};

/// Spins until `pred()` is true. There is no timeout here: ctest's timeout catches a hang.
/// Used to wait for an observable state change, never as a timing guess.
template <class Pred> void spin_until(Pred pred) {
  while (!pred()) {
    std::this_thread::yield();
  }
}

/// Spins until `pred()` is true or `timeout` has passed; returns the last `pred()`. The timeout
/// only turns a hang into a clear test failure: the test is correct as long as the condition
/// arrives at all, so a slow machine cannot make it fail.
template <class Pred>
bool spin_until_for(Pred pred,
                    std::chrono::steady_clock::duration timeout = std::chrono::seconds(10)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!pred()) {
    if (std::chrono::steady_clock::now() >= deadline) {
      return pred();
    }
    std::this_thread::yield();
  }
  return true;
}

/// Shows that `threads` threads block, then that `wake` releases them, without sleeps
/// (requirements §6.2.4):
/// 1. Starts the threads, each running `call(i)`.
/// 2. Spins until `all_blocked()`, which reads a wait counter that the queue sets under its
///    mutex just before waiting. The wait releases the mutex atomically, so from then on each
///    thread is inside the wait with a false predicate and cannot return on its own.
/// 3. Checks that no thread has returned (a fact at this point, not a timing guess).
/// 4. Runs `wake`, then joins every thread. A missed wake-up hangs here and ctest times out.
template <class Call, class AllBlocked, class Wake>
::testing::AssertionResult all_block_until_woken(std::size_t threads, Call call,
                                                 AllBlocked all_blocked, Wake wake) {
  std::atomic<std::size_t> returned_early{0};
  std::atomic<bool> woken{false};
  {
    std::vector<JoiningThread> running;
    running.reserve(threads);
    for (std::size_t i = 0; i < threads; ++i) {
      running.emplace_back([&, i] {
        call(i);
        if (!woken.load()) {
          ++returned_early;
        }
      });
    }
    spin_until(all_blocked);
    woken = true;
    wake();
  } // Joins every thread.
  if (returned_early.load() != 0) {
    return ::testing::AssertionFailure()
           << returned_early.load() << " thread(s) returned before being woken";
  }
  return ::testing::AssertionSuccess();
}

/// all_block_until_woken for one thread.
template <class Call, class Blocked, class Wake>
::testing::AssertionResult blocks_until_woken(Call call, Blocked blocked, Wake wake) {
  return all_block_until_woken(1, [&](std::size_t /*unused*/) { call(); }, blocked, wake);
}

} // namespace mda::test
