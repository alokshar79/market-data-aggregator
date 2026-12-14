#include "mda/queue/spsc_ring.hpp"

#include <cstddef>
#include <cstdint>
#include <numeric>
#include <ostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "thread_helpers.hpp"

namespace mda {
namespace {

using test::JoiningThread;

/// Long enough to defeat the small-string optimisation, so a moved-from copy would be empty.
std::string payload(std::uint64_t i) {
  return "payload-0123456789-0123456789-" + std::to_string(i);
}

/// Pops until the ring is empty.
std::vector<std::string> drain(SpscRing<std::string>& ring) {
  std::vector<std::string> out;
  std::string item;
  while (ring.try_pop(item)) {
    out.push_back(item);
  }
  return out;
}

// ---------------------------------------------------------------------------------------------
// Constructor.

/// True if the ring accepts `capacity` and reports it back; false if it throws.
bool constructs_with(std::size_t capacity) {
  try {
    const SpscRing<int> ring(capacity);
    return ring.capacity() == capacity;
  } catch (const std::invalid_argument&) {
    return false;
  }
}

struct CapacityRow {
  std::string name;
  std::size_t capacity;
  bool valid;
};

std::ostream& operator<<(std::ostream& os, const CapacityRow& r) {
  return os << r.name;
}

class SpscRingCapacityTest : public ::testing::TestWithParam<CapacityRow> {};

TEST_P(SpscRingCapacityTest, AcceptsOnlyPowersOfTwo) {
  EXPECT_EQ(constructs_with(GetParam().capacity), GetParam().valid);
}

INSTANTIATE_TEST_SUITE_P(
    Table, SpscRingCapacityTest,
    ::testing::Values(CapacityRow{"Zero", 0, false}, CapacityRow{"Three", 3, false},
                      CapacityRow{"Six", 6, false}, CapacityRow{"OneThousand", 1000, false},
                      CapacityRow{"One", 1, true}, CapacityRow{"Two", 2, true},
                      CapacityRow{"Default16384", 16384, true}),
    [](const ::testing::TestParamInfo<CapacityRow>& info) { return info.param.name; });

// ---------------------------------------------------------------------------------------------
// Full and empty.

TEST(SpscRingTest, PopOnEmptyFailsAndLeavesOutputUntouched) {
  SpscRing<std::string> ring(4);
  std::string out = "unchanged";
  EXPECT_FALSE(ring.try_pop(out));
  EXPECT_EQ(out, "unchanged");
}

/// Pushes payload(i) for each i; returns how many the ring accepted.
std::size_t push_payloads(SpscRing<std::string>& ring, const std::vector<std::uint64_t>& ids) {
  std::size_t accepted = 0;
  for (const std::uint64_t id : ids) {
    std::string item = payload(id);
    accepted += ring.try_push(item) ? 1 : 0;
  }
  return accepted;
}

TEST(SpscRingTest, PushOnFullFailsAndLeavesItemUntouched) {
  SpscRing<std::string> ring(4);
  EXPECT_EQ(push_payloads(ring, {0, 1, 2, 3}), 4U);
  std::string rejected = payload(99);
  EXPECT_FALSE(ring.try_push(rejected));
  EXPECT_EQ(rejected, payload(99)); // Not moved from: the PendingPublishQueue contract (M3).
}

TEST(SpscRingTest, OnePopMakesRoomForExactlyOnePush) {
  SpscRing<std::string> ring(4);
  EXPECT_EQ(push_payloads(ring, {0, 1, 2, 3}), 4U);
  std::string out;
  EXPECT_TRUE(ring.try_pop(out));
  EXPECT_EQ(out, payload(0));
  EXPECT_EQ(push_payloads(ring, {99, 100}), 1U);
  EXPECT_EQ(drain(ring),
            (std::vector<std::string>{payload(1), payload(2), payload(3), payload(99)}));
}

// ---------------------------------------------------------------------------------------------
// Wrap-around: the free-running counters pass many multiples of the capacity.

/// Pushes `batch` items then pops them, for `laps` laps, checking order, that a full ring
/// refuses a push, and that the ring is empty after each lap.
::testing::AssertionResult run_laps(std::size_t capacity, std::size_t batch, int laps) {
  SpscRing<std::uint64_t> ring(capacity);
  std::uint64_t pushed = 0;
  std::uint64_t popped = 0;
  std::uint64_t out = 0;
  for (int lap = 0; lap < laps; ++lap) {
    for (std::size_t i = 0; i < batch; ++i) {
      std::uint64_t item = pushed++;
      if (!ring.try_push(item)) {
        return ::testing::AssertionFailure() << "lap " << lap << ": push " << item << " refused";
      }
    }
    std::uint64_t extra = 0;
    if (batch == capacity && ring.try_push(extra)) {
      return ::testing::AssertionFailure() << "lap " << lap << ": push into a full ring succeeded";
    }
    for (std::size_t i = 0; i < batch; ++i) {
      if (!ring.try_pop(out) || out != popped) {
        return ::testing::AssertionFailure() << "lap " << lap << ": expected " << popped;
      }
      ++popped;
    }
    if (ring.try_pop(out)) {
      return ::testing::AssertionFailure() << "lap " << lap << ": ring not empty";
    }
  }
  return ::testing::AssertionSuccess();
}

struct WrapRow {
  std::string name;
  std::size_t capacity;
  std::size_t batch; ///< Items pushed then popped per lap (<= capacity).
};

std::ostream& operator<<(std::ostream& os, const WrapRow& r) {
  return os << r.name;
}

class SpscRingWrapTest : public ::testing::TestWithParam<WrapRow> {};

TEST_P(SpscRingWrapTest, KeepsOrderAcrossLaps) {
  EXPECT_TRUE(run_laps(GetParam().capacity, GetParam().batch, 1000));
}

INSTANTIATE_TEST_SUITE_P(Table, SpscRingWrapTest,
                         ::testing::Values(WrapRow{"Cap1Batch1", 1, 1}, WrapRow{"Cap4Batch3", 4, 3},
                                           WrapRow{"Cap4Batch4", 4, 4},
                                           WrapRow{"Cap8Batch5", 8, 5}),
                         [](const ::testing::TestParamInfo<WrapRow>& info) {
                           return info.param.name;
                         });

// ---------------------------------------------------------------------------------------------
// 1x1 stress: a small ring is often full and often empty. Run under tsan as well.

/// Sends make(0..count-1) through a ring of `capacity` from this thread to a consumer thread.
/// Returns how many items arrived different from expected or out of order.
template <class T, class Make>
std::uint64_t run_spsc_stress(std::size_t capacity, std::uint64_t count, Make make) {
  SpscRing<T> ring(capacity);
  std::uint64_t mismatches = 0;
  JoiningThread consumer([&] {
    T out{};
    for (std::uint64_t expected = 0; expected < count;) {
      if (!ring.try_pop(out)) {
        std::this_thread::yield();
        continue;
      }
      mismatches += (out == make(expected)) ? 0 : 1;
      ++expected;
    }
  });
  for (std::uint64_t i = 0; i < count; ++i) {
    T item = make(i);
    while (!ring.try_push(item)) { // `item` stays intact after each failed push.
      std::this_thread::yield();
    }
  }
  consumer.join();
  return mismatches;
}

TEST(SpscRingStressTest, OneProducerOneConsumerKeepsOrder) {
  EXPECT_EQ(run_spsc_stress<std::uint64_t>(16, 1'000'000, [](std::uint64_t i) { return i; }), 0U);
}

TEST(SpscRingStressTest, StringPayloadsMoveIntactAcrossThreads) {
  EXPECT_EQ(run_spsc_stress<std::string>(8, 100'000, payload), 0U);
}

// ---------------------------------------------------------------------------------------------
// Termination: the consumer loop from requirements §6.2.2 must see every item pushed before
// close(), however the two threads interleave.

std::vector<std::uint64_t> run_until_closed(std::size_t capacity, std::uint64_t count) {
  SpscRing<std::uint64_t> ring(capacity);
  std::vector<std::uint64_t> received;
  received.reserve(count);
  JoiningThread consumer([&] {
    std::uint64_t out = 0;
    for (;;) {
      const bool closed = ring.closed(); // Read before the final emptiness check.
      std::size_t drained = 0;
      while (ring.try_pop(out)) {
        received.push_back(out);
        ++drained;
      }
      if (drained != 0) {
        continue;
      }
      if (closed) {
        break;
      }
      std::this_thread::yield();
    }
  });
  for (std::uint64_t i = 0; i < count; ++i) {
    std::uint64_t item = i;
    while (!ring.try_push(item)) {
      std::this_thread::yield();
    }
  }
  ring.close();
  consumer.join();
  return received;
}

TEST(SpscRingStressTest, ConsumerSeesEveryItemPushedBeforeClose) {
  constexpr std::uint64_t kCount = 200'000;
  std::vector<std::uint64_t> expected(kCount);
  std::iota(expected.begin(), expected.end(), 0);
  EXPECT_EQ(run_until_closed(16, kCount), expected);
}

} // namespace
} // namespace mda
