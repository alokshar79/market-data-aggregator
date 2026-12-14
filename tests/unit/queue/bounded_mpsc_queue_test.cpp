#include "mda/queue/bounded_mpsc_queue.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ostream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "thread_helpers.hpp"

// The blocking tests show that a thread is blocked without sleeps: see all_block_until_woken in
// thread_helpers.hpp and requirements §6.2.4.

namespace mda {
namespace {

using test::all_block_until_woken;
using test::blocks_until_woken;
using test::JoiningThread;
using namespace std::chrono_literals;

const char* to_string(PopStatus s) {
  switch (s) {
  case PopStatus::kItems:
    return "kItems";
  case PopStatus::kTimeout:
    return "kTimeout";
  case PopStatus::kClosed:
    return "kClosed";
  }
  return "?";
}

/// What one pop call returned, so a test checks status and items with one comparison.
struct Batch {
  PopStatus status;
  std::vector<int> items;
};

bool operator==(const Batch& a, const Batch& b) {
  return a.status == b.status && a.items == b.items;
}

void PrintTo(const Batch& b, std::ostream* os) {
  *os << to_string(b.status) << " " << ::testing::PrintToString(b.items);
}

Batch take_wait(BoundedMpscQueue<int>& q, std::size_t max) {
  Batch b{PopStatus::kItems, {}};
  b.status = q.pop_batch(b.items, max);
  return b;
}

Batch take_for(BoundedMpscQueue<int>& q, std::size_t max, std::chrono::nanoseconds timeout) {
  Batch b{PopStatus::kItems, {}};
  b.status = q.pop_batch_for(b.items, max, timeout);
  return b;
}

Batch take_now(BoundedMpscQueue<int>& q, std::size_t max) {
  return take_for(q, max, 0ns);
}

/// Pushes every value; returns false if any push failed. Never blocks if they fit.
bool fill(BoundedMpscQueue<int>& q, const std::vector<int>& values) {
  bool ok = true;
  for (const int v : values) {
    ok = q.push(int{v}) && ok;
  }
  return ok;
}

// ---------------------------------------------------------------------------------------------
// Single-threaded scenario table. Every row avoids a blocking call that nothing could wake.

enum class Op : std::uint8_t { kPush, kPop, kPopNow, kClose };

struct Step {
  Op op;
  int value;       ///< kPush: the item.
  std::size_t max; ///< kPop / kPopNow: batch limit.
  bool push_ok;    ///< kPush: expected result.
  Batch expected;  ///< kPop / kPopNow: expected result.
};

Step push(int value, bool ok = true) {
  return {Op::kPush, value, 0, ok, {PopStatus::kItems, {}}};
}
/// Blocking pop_batch. Only used where the queue is non-empty or closed.
Step pop(std::size_t max, PopStatus status, std::vector<int> items = {}) {
  return {Op::kPop, 0, max, false, {status, std::move(items)}};
}
/// pop_batch_for with a zero timeout: never waits.
Step pop_now(std::size_t max, PopStatus status, std::vector<int> items = {}) {
  return {Op::kPopNow, 0, max, false, {status, std::move(items)}};
}
Step close_queue() {
  return {Op::kClose, 0, 0, false, {PopStatus::kItems, {}}};
}

/// Runs one step. `out` is shared across the row's steps, so every pop also checks that the
/// queue clears it first.
::testing::AssertionResult run_step(BoundedMpscQueue<int>& q, std::vector<int>& out,
                                    const Step& step) {
  switch (step.op) {
  case Op::kPush: {
    const bool ok = q.push(int{step.value});
    if (ok != step.push_ok) {
      return ::testing::AssertionFailure() << "push(" << step.value << ") returned " << ok;
    }
    return ::testing::AssertionSuccess();
  }
  case Op::kPop:
  case Op::kPopNow: {
    const PopStatus status =
        step.op == Op::kPop ? q.pop_batch(out, step.max) : q.pop_batch_for(out, step.max, 0ns);
    const Batch got{status, out};
    if (!(got == step.expected)) {
      return ::testing::AssertionFailure() << "got " << ::testing::PrintToString(got) << ", want "
                                           << ::testing::PrintToString(step.expected);
    }
    return ::testing::AssertionSuccess();
  }
  case Op::kClose:
    q.close();
    return ::testing::AssertionSuccess();
  }
  return ::testing::AssertionFailure() << "unknown op";
}

struct Scenario {
  std::string name;
  std::size_t capacity;
  std::vector<Step> steps;
};

std::ostream& operator<<(std::ostream& os, const Scenario& s) {
  return os << s.name;
}

class MpscScenarioTest : public ::testing::TestWithParam<Scenario> {};

TEST_P(MpscScenarioTest, Steps) {
  const Scenario& s = GetParam();
  BoundedMpscQueue<int> q(s.capacity);
  std::vector<int> out{-1, -2, -3}; // Stale contents that every pop must clear.
  for (std::size_t i = 0; i < s.steps.size(); ++i) {
    EXPECT_TRUE(run_step(q, out, s.steps[i])) << "step " << i;
  }
}

INSTANTIATE_TEST_SUITE_P(
    Table, MpscScenarioTest,
    ::testing::Values(
        Scenario{"FifoOrder",
                 4,
                 {push(1), push(2), push(3), pop(10, PopStatus::kItems, {1, 2, 3}),
                  pop_now(10, PopStatus::kTimeout)}},
        Scenario{"MaxLimitsBatch",
                 8,
                 {push(1), push(2), push(3), push(4), push(5), pop(2, PopStatus::kItems, {1, 2}),
                  pop(2, PopStatus::kItems, {3, 4}), pop(2, PopStatus::kItems, {5})}},
        Scenario{"FillToCapacityThenDrain",
                 3,
                 {push(1), push(2), push(3), pop_now(8, PopStatus::kItems, {1, 2, 3}), push(4),
                  pop_now(8, PopStatus::kItems, {4})}},
        Scenario{"EmptyOpenQueueTimesOut",
                 4,
                 {pop_now(4, PopStatus::kTimeout), push(7), pop_now(4, PopStatus::kItems, {7}),
                  pop_now(4, PopStatus::kTimeout)}},
        Scenario{"PushAfterCloseFails",
                 4,
                 {close_queue(), push(1, false), pop(4, PopStatus::kClosed),
                  pop_now(4, PopStatus::kClosed)}},
        Scenario{"DrainAfterClose",
                 4,
                 {push(1), push(2), push(3), close_queue(), push(4, false),
                  pop(2, PopStatus::kItems, {1, 2}), pop_now(2, PopStatus::kItems, {3}),
                  pop(2, PopStatus::kClosed), pop_now(2, PopStatus::kClosed),
                  pop(2, PopStatus::kClosed)}},
        Scenario{"CloseIsIdempotent",
                 4,
                 {push(1), close_queue(), close_queue(), pop(4, PopStatus::kItems, {1}),
                  pop(4, PopStatus::kClosed)}},
        Scenario{
            "CapacityOne",
            1,
            {push(1), pop(1, PopStatus::kItems, {1}), push(2), pop(5, PopStatus::kItems, {2})}}),
    [](const ::testing::TestParamInfo<Scenario>& info) { return info.param.name; });

TEST(BoundedMpscQueueTest, ZeroCapacityThrows) {
  EXPECT_THROW(BoundedMpscQueue<int>{0}, std::invalid_argument);
}

TEST(BoundedMpscQueueTest, PushAfterCloseLeavesItemUntouched) {
  BoundedMpscQueue<std::string> q(2);
  q.close();
  const std::string original(64, 'x'); // Too long for the small-string optimisation.
  std::string item = original;
  EXPECT_FALSE(q.push(std::move(item)));
  // NOLINTNEXTLINE(bugprone-use-after-move): the contract is that a failed push does not move.
  EXPECT_EQ(item, original);
}

// ---------------------------------------------------------------------------------------------
// Blocking when empty.

TEST(BoundedMpscQueueBlockingTest, ConsumerBlocksWhenEmptyWokenByPush) {
  BoundedMpscQueue<int> q(4);
  Batch got{};
  bool pushed = false;
  EXPECT_TRUE(blocks_until_woken([&] { got = take_wait(q, 8); },
                                 [&] { return q.consumer_waiting(); },
                                 [&] { pushed = q.push(42); }));
  EXPECT_TRUE(pushed);
  EXPECT_EQ(got, (Batch{PopStatus::kItems, {42}}));
  EXPECT_FALSE(q.consumer_waiting());
}

TEST(BoundedMpscQueueBlockingTest, ConsumerBlocksWhenEmptyWokenByClose) {
  BoundedMpscQueue<int> q(4);
  Batch got{};
  EXPECT_TRUE(blocks_until_woken([&] { got = take_wait(q, 8); },
                                 [&] { return q.consumer_waiting(); }, [&] { q.close(); }));
  EXPECT_EQ(got, (Batch{PopStatus::kClosed, {}}));
}

TEST(BoundedMpscQueueBlockingTest, TimedPopWokenByPushBeforeDeadline) {
  BoundedMpscQueue<int> q(4);
  Batch got{};
  bool pushed = false;
  // kItems (not kTimeout) proves the wait ended because of the push.
  EXPECT_TRUE(blocks_until_woken([&] { got = take_for(q, 8, 60s); },
                                 [&] { return q.consumer_waiting(); },
                                 [&] { pushed = q.push(7); }));
  EXPECT_TRUE(pushed);
  EXPECT_EQ(got, (Batch{PopStatus::kItems, {7}}));
}

TEST(BoundedMpscQueueBlockingTest, TimedPopWokenByClose) {
  BoundedMpscQueue<int> q(4);
  Batch got{};
  EXPECT_TRUE(blocks_until_woken([&] { got = take_for(q, 8, 60s); },
                                 [&] { return q.consumer_waiting(); }, [&] { q.close(); }));
  EXPECT_EQ(got, (Batch{PopStatus::kClosed, {}}));
}

TEST(BoundedMpscQueueBlockingTest, TimedPopTimesOutWhenNothingArrives) {
  BoundedMpscQueue<int> q(4);
  EXPECT_EQ(take_for(q, 8, 1ms), (Batch{PopStatus::kTimeout, {}}));
  EXPECT_FALSE(q.consumer_waiting());
}

// ---------------------------------------------------------------------------------------------
// Blocking when full.

TEST(BoundedMpscQueueBlockingTest, ProducerBlocksWhenFullWokenByPop) {
  BoundedMpscQueue<int> q(2);
  ASSERT_TRUE(fill(q, {1, 2}));
  bool pushed = false;
  Batch popped{};
  EXPECT_TRUE(blocks_until_woken([&] { pushed = q.push(3); },
                                 [&] { return q.waiting_producers() == 1; },
                                 [&] { popped = take_wait(q, 1); }));
  EXPECT_TRUE(pushed);
  EXPECT_EQ(popped, (Batch{PopStatus::kItems, {1}}));
  EXPECT_EQ(q.waiting_producers(), 0U);
  // The blocked item lands after the ones already queued.
  EXPECT_EQ(take_now(q, 8), (Batch{PopStatus::kItems, {2, 3}}));
}

TEST(BoundedMpscQueueBlockingTest, ProducerBlocksWhenFullWokenByClose) {
  BoundedMpscQueue<int> q(2);
  ASSERT_TRUE(fill(q, {1, 2}));
  bool pushed = true;
  EXPECT_TRUE(blocks_until_woken([&] { pushed = q.push(3); },
                                 [&] { return q.waiting_producers() == 1; }, [&] { q.close(); }));
  EXPECT_FALSE(pushed); // Woken by close: not enqueued (DD-20, Q3).
  EXPECT_EQ(take_wait(q, 8), (Batch{PopStatus::kItems, {1, 2}}));
  EXPECT_EQ(take_wait(q, 8), (Batch{PopStatus::kClosed, {}}));
}

// ---------------------------------------------------------------------------------------------
// push_for: a push that waits at most a timeout (requirements §6.4.2, DD-22 Q1).

TEST(BoundedMpscQueuePushForTest, OnFullTimesOutAndKeepsItem) {
  BoundedMpscQueue<std::string> q(1);
  ASSERT_TRUE(q.push(std::string("first")));
  const std::string original(64, 'x'); // Too long for the small-string optimisation.
  std::string item = original;
  EXPECT_EQ(q.push_for(std::move(item), 0ns), PushStatus::kTimeout);
  // NOLINTNEXTLINE(bugprone-use-after-move): the contract is that a failed push does not move.
  EXPECT_EQ(item, original);
  EXPECT_EQ(q.waiting_producers(), 0U);
}

TEST(BoundedMpscQueuePushForTest, PushesAtOnceWhenThereIsSpace) {
  BoundedMpscQueue<int> q(2);
  EXPECT_EQ(q.push_for(1, 0ns), PushStatus::kPushed);
  EXPECT_EQ(take_now(q, 8), (Batch{PopStatus::kItems, {1}}));
}

TEST(BoundedMpscQueuePushForTest, BlocksUntilPop) {
  BoundedMpscQueue<int> q(1);
  ASSERT_TRUE(fill(q, {1}));
  PushStatus status = PushStatus::kTimeout;
  Batch popped{};
  // kPushed (not kTimeout) proves the wait ended because of the pop.
  EXPECT_TRUE(blocks_until_woken([&] { status = q.push_for(2, 60s); },
                                 [&] { return q.waiting_producers() == 1; },
                                 [&] { popped = take_wait(q, 1); }));
  EXPECT_EQ(status, PushStatus::kPushed);
  EXPECT_EQ(popped, (Batch{PopStatus::kItems, {1}}));
  EXPECT_EQ(take_now(q, 8), (Batch{PopStatus::kItems, {2}}));
}

TEST(BoundedMpscQueuePushForTest, WokenByCloseKeepsItem) {
  BoundedMpscQueue<std::string> q(1);
  ASSERT_TRUE(q.push(std::string("first")));
  const std::string original(64, 'y');
  std::string item = original;
  PushStatus status = PushStatus::kPushed;
  EXPECT_TRUE(blocks_until_woken([&] { status = q.push_for(std::move(item), 60s); },
                                 [&] { return q.waiting_producers() == 1; }, [&] { q.close(); }));
  EXPECT_EQ(status, PushStatus::kClosed);
  // NOLINTNEXTLINE(bugprone-use-after-move): the contract is that a failed push does not move.
  EXPECT_EQ(item, original);
}

TEST(BoundedMpscQueuePushForTest, AfterCloseReturnsClosed) {
  BoundedMpscQueue<int> q(4);
  q.close();
  EXPECT_EQ(q.push_for(1, 0ns), PushStatus::kClosed);
  EXPECT_EQ(take_now(q, 8), (Batch{PopStatus::kClosed, {}}));
}

TEST(BoundedMpscQueueBlockingTest, OnePopBatchWakesAllBlockedProducers) {
  constexpr std::size_t kProducers = 4;
  BoundedMpscQueue<int> q(kProducers);
  ASSERT_TRUE(fill(q, {0, 1, 2, 3}));
  std::atomic<std::size_t> succeeded{0};
  Batch popped{};
  // One pop frees every slot. If it notified only one producer, the join inside the helper
  // would hang on the others and ctest would time out.
  EXPECT_TRUE(all_block_until_woken(
      kProducers,
      [&](std::size_t i) {
        if (q.push(10 + static_cast<int>(i))) {
          ++succeeded;
        }
      },
      [&] { return q.waiting_producers() == kProducers; },
      [&] { popped = take_wait(q, kProducers); }));
  EXPECT_EQ(popped, (Batch{PopStatus::kItems, {0, 1, 2, 3}}));
  EXPECT_EQ(succeeded.load(), kProducers);
  Batch rest = take_now(q, 8);
  std::sort(rest.items.begin(), rest.items.end()); // Producers race, so order is arbitrary.
  EXPECT_EQ(rest, (Batch{PopStatus::kItems, {10, 11, 12, 13}}));
}

// ---------------------------------------------------------------------------------------------
// N-producer stress: a small capacity makes producers block often. Run under tsan as well.

struct StressResult {
  std::size_t received = 0;
  std::size_t out_of_order = 0;
  std::size_t failed_pushes = 0;
  std::vector<std::size_t> per_producer; ///< Items received in order from each producer.
};

StressResult run_mpsc_stress(std::size_t producers, std::size_t per_producer,
                             std::size_t capacity) {
  using Item = std::pair<std::size_t, std::size_t>; // (producer, sequence)
  BoundedMpscQueue<Item> q(capacity);
  StressResult r;
  r.per_producer.assign(producers, 0);
  std::atomic<std::size_t> failed{0};

  JoiningThread consumer([&] {
    std::vector<Item> batch;
    while (q.pop_batch(batch, 512) != PopStatus::kClosed) {
      for (const auto& [producer, seq] : batch) {
        ++r.received;
        if (producer >= producers || seq != r.per_producer[producer]) {
          ++r.out_of_order;
          continue;
        }
        ++r.per_producer[producer];
      }
    }
  });
  {
    std::vector<JoiningThread> running;
    running.reserve(producers);
    for (std::size_t p = 0; p < producers; ++p) {
      running.emplace_back([&q, &failed, p, per_producer] {
        for (std::size_t i = 0; i < per_producer; ++i) {
          if (!q.push(Item{p, i})) {
            ++failed;
          }
        }
      });
    }
  } // Producers joined here, before close (the shutdown order of requirements §7).
  q.close();
  consumer.join();
  r.failed_pushes = failed.load();
  return r;
}

TEST(BoundedMpscQueueStressTest, ManyProducersKeepPerProducerOrderAndLoseNothing) {
  constexpr std::size_t kProducers = 4;
  constexpr std::size_t kPerProducer = 50'000;
  const StressResult r = run_mpsc_stress(kProducers, kPerProducer, 64);
  EXPECT_EQ(r.failed_pushes, 0U);
  EXPECT_EQ(r.out_of_order, 0U);
  EXPECT_EQ(r.received, kProducers * kPerProducer);
  EXPECT_EQ(r.per_producer, std::vector<std::size_t>(kProducers, kPerProducer));
}

} // namespace
} // namespace mda
