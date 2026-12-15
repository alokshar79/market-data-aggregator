#include "mda/core/parser.hpp"
#include "mda/core/quote.hpp"
#include "mda/core/stats.hpp"
#include "mda/engine/feed_handler.hpp"
#include "mda/queue/bounded_mpsc_queue.hpp"
#include "mda/sim/quote_generator.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "thread_helpers.hpp"

// The feed-handler thread with a real ingest queue (requirements §6.4.6). Only one test sleeps,
// and not for correctness (BlockedQuoteSurvivesPushTimeouts). The others wait for an observable
// state (state(), lines_generated(), waiting_producers()), and spin_until_for turns a hang into a
// failure after 10 s. Counters are read after stop(), because the join gives happens-before and a
// relaxed counter is not a synchronisation channel.

namespace mda {
namespace {

using test::JoiningThread;
using test::spin_until_for;
using namespace std::chrono_literals;

const std::vector<std::string> kInstruments{"EURUSD", "GBPUSD", "USDJPY"};
constexpr std::size_t kBigQueue = 16'384;

FeedConfig config(std::string source, std::uint64_t seed, double ratio, std::uint64_t max_lines) {
  FeedConfig c;
  c.source_id = std::move(source);
  c.instruments = kInstruments;
  c.invalid_ratio = ratio;
  c.seed = seed;
  c.max_lines = max_lines;
  return c;
}

std::int64_t steady_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

/// Everything in the queue now, without waiting.
std::vector<Quote> drain(BoundedMpscQueue<Quote>& q) {
  std::vector<Quote> all;
  std::vector<Quote> batch;
  while (q.pop_batch_for(batch, 512, 0ns) == PopStatus::kItems) {
    for (Quote& quote : batch) {
      all.push_back(std::move(quote));
    }
  }
  return all;
}

/// What a handler with `c` must produce, from a second generator with the same seed. The
/// timestamps differ (the handler uses the clock) but nothing else depends on them.
struct Expected {
  std::array<std::uint64_t, kRejectReasonCount> per_reason{};
  std::vector<Quote> valid;
};

Expected expected_for(const FeedConfig& c) {
  QuoteGenerator gen(c.source_id, c.instruments, c.invalid_ratio, c.seed);
  Expected e;
  for (std::uint64_t i = 0; i < c.max_lines; ++i) {
    const GeneratedLine line = gen.next(static_cast<std::int64_t>(i) + 1);
    ++e.per_reason.at(static_cast<std::size_t>(line.expected));
    if (line.expected == RejectReason::None) {
      e.valid.push_back(parse_quote_line(line.text).value_or(Quote{}));
    }
  }
  return e;
}

/// Runs stop() on a helper thread and requires it to return within the 10 s deadline. Each test
/// makes the slow path an hour long, so returning at all shows the wait was interrupted.
::testing::AssertionResult stops_promptly(FeedHandler& handler) {
  std::atomic<bool> returned{false};
  const JoiningThread stopper([&] {
    handler.stop();
    returned = true;
  });
  if (!spin_until_for([&] { return returned.load(); })) {
    return ::testing::AssertionFailure() << "stop() did not return within the deadline";
  }
  return ::testing::AssertionSuccess();
}

::testing::AssertionResult same_fields(const Quote& got, const Quote& want, std::size_t i) {
  if (got.source != want.source || got.instrument != want.instrument || got.bid != want.bid ||
      got.offer != want.offer) {
    return ::testing::AssertionFailure()
           << "quote " << i << ": got " << got.source << "," << got.instrument << "," << got.bid
           << "," << got.offer << " want " << want.source << "," << want.instrument << ","
           << want.bid << "," << want.offer;
  }
  return ::testing::AssertionSuccess();
}

/// Compares the queue's quotes with the expected valid quotes, in order.
::testing::AssertionResult quotes_match(const std::vector<Quote>& got,
                                        const std::vector<Quote>& want) {
  if (got.size() != want.size()) {
    return ::testing::AssertionFailure() << got.size() << " quotes, expected " << want.size();
  }
  for (std::size_t i = 0; i < got.size(); ++i) {
    auto r = same_fields(got[i], want[i], i);
    if (!r) {
      return r;
    }
  }
  return ::testing::AssertionSuccess();
}

/// Stats::ingest equals the counts of the generator's tags.
::testing::AssertionResult counts_match(const Stats& stats, const Expected& want) {
  if (stats.ingest.accepted.get() != want.valid.size()) {
    return ::testing::AssertionFailure()
           << "accepted " << stats.ingest.accepted.get() << ", expected " << want.valid.size();
  }
  for (std::size_t r = 1; r < kRejectReasonCount; ++r) {
    if (stats.ingest.rejected.at(r).get() != want.per_reason.at(r)) {
      return ::testing::AssertionFailure() << "rejected[" << to_string(static_cast<RejectReason>(r))
                                           << "] = " << stats.ingest.rejected.at(r).get()
                                           << ", expected " << want.per_reason.at(r);
    }
  }
  return ::testing::AssertionSuccess();
}

/// Timestamps strictly increase; recv_ns (if bounds are given) lies within [before, after].
::testing::AssertionResult well_stamped(const std::vector<Quote>& got, std::int64_t before = 0,
                                        std::int64_t after = INT64_MAX) {
  for (std::size_t i = 0; i < got.size(); ++i) {
    if (got[i].recv_ns < before || got[i].recv_ns > after) {
      return ::testing::AssertionFailure() << "quote " << i << ": recv_ns out of range";
    }
    if (i > 0 && got[i].ts_ns <= got[i - 1].ts_ns) {
      return ::testing::AssertionFailure() << "quote " << i << ": ts_ns did not increase";
    }
  }
  return ::testing::AssertionSuccess();
}

/// Pops into `got` until it holds `n` quotes (10 s deadline).
::testing::AssertionResult drain_until(BoundedMpscQueue<Quote>& q, std::size_t n,
                                       std::vector<Quote>& got) {
  const bool ok = spin_until_for([&] {
    for (Quote& quote : drain(q)) {
      got.push_back(std::move(quote));
    }
    return got.size() >= n;
  });
  if (!ok || got.size() != n) {
    return ::testing::AssertionFailure() << "got " << got.size() << " quotes, expected " << n;
  }
  return ::testing::AssertionSuccess();
}

::testing::AssertionResult finishes(FeedHandler& handler) {
  if (!spin_until_for([&] { return handler.state() == FeedState::kFinished; })) {
    return ::testing::AssertionFailure() << handler.source_id() << " did not finish";
  }
  return ::testing::AssertionSuccess();
}

// ---------------------------------------------------------------------------------------------
// Counting: every rule, V-3 spoofing included, through the real handler.

struct CountRow {
  const char* name;
  double ratio;
};

std::ostream& operator<<(std::ostream& os, const CountRow& r) {
  return os << r.name;
}

class FeedHandlerCountTest : public ::testing::TestWithParam<CountRow> {};

TEST_P(FeedHandlerCountTest, CountsMatchGeneratorTags) {
  const FeedConfig c = config("SRC_A", 17, GetParam().ratio, 10'000);
  const Expected want = expected_for(c);
  BoundedMpscQueue<Quote> q(kBigQueue);
  Stats stats;
  FeedHandler handler(c, q, stats);
  handler.start();
  ASSERT_TRUE(finishes(handler));
  handler.stop();
  EXPECT_EQ(handler.lines_generated(), c.max_lines);
  EXPECT_TRUE(counts_match(stats, want));
  EXPECT_TRUE(quotes_match(drain(q), want.valid));
}

INSTANTIATE_TEST_SUITE_P(Table, FeedHandlerCountTest,
                         ::testing::Values(CountRow{"AllValid", 0.0}, CountRow{"MostlyValid", 0.3},
                                           CountRow{"AllInvalid", 1.0}),
                         [](const ::testing::TestParamInfo<CountRow>& info) {
                           return std::string(info.param.name);
                         });

TEST(FeedHandlerTest, RecvNsStampedAndTimestampsIncrease) {
  BoundedMpscQueue<Quote> q(kBigQueue);
  Stats stats;
  FeedHandler handler(config("SRC_A", 1, 0.0, 2000), q, stats);
  const std::int64_t before = steady_ns();
  handler.start();
  ASSERT_TRUE(finishes(handler));
  handler.stop();
  const std::int64_t after = steady_ns();
  const std::vector<Quote> got = drain(q);
  EXPECT_EQ(got.size(), 2000U);
  EXPECT_TRUE(well_stamped(got, before, after));
}

TEST(FeedHandlerTest, SeveralSourcesKeepTheirOrder) {
  BoundedMpscQueue<Quote> q(kBigQueue);
  Stats stats;
  std::vector<std::unique_ptr<FeedHandler>> handlers;
  std::map<std::string, std::vector<Quote>> want;
  std::uint64_t valid_total = 0;
  for (const FeedConfig& c : {config("SRC_A", 1, 0.1, 5000), config("SRC_B", 2, 0.1, 5000),
                              config("SRC_C", 3, 0.1, 5000)}) {
    want[c.source_id] = expected_for(c).valid;
    valid_total += want[c.source_id].size();
    handlers.push_back(std::make_unique<FeedHandler>(c, q, stats));
  }
  for (auto& h : handlers) {
    h->start();
  }
  for (auto& h : handlers) {
    ASSERT_TRUE(finishes(*h));
    h->stop();
  }
  EXPECT_EQ(stats.ingest.accepted.get(), valid_total);
  std::map<std::string, std::vector<Quote>> got;
  for (Quote& quote : drain(q)) {
    got[quote.source].push_back(std::move(quote));
  }
  for (const auto& [source, quotes] : want) {
    EXPECT_TRUE(quotes_match(got[source], quotes)) << source;
  }
}

// ---------------------------------------------------------------------------------------------
// Backpressure and stop.

TEST(FeedHandlerTest, BackpressureBlocksSourceUntilDrained) {
  constexpr std::uint64_t kLines = 1000;
  BoundedMpscQueue<Quote> q(4);
  Stats stats;
  FeedConfig c = config("SRC_A", 1, 0.0, kLines);
  c.poll_interval = 1ms; // Many push_for timeouts: each must retry, not drop the quote.
  FeedHandler handler(c, q, stats);
  handler.start();
  ASSERT_TRUE(spin_until_for([&] { return q.waiting_producers() == 1; }));
  // Blocked on the full queue: the source cannot run ahead of its consumer.
  EXPECT_LT(handler.lines_generated(), kLines);
  EXPECT_EQ(handler.state(), FeedState::kRunning);

  std::vector<Quote> got;
  ASSERT_TRUE(drain_until(q, kLines, got));
  ASSERT_TRUE(finishes(handler));
  handler.stop();
  EXPECT_EQ(stats.ingest.accepted.get(), kLines);
  EXPECT_TRUE(well_stamped(got));
}

TEST(FeedHandlerTest, BlockedQuoteSurvivesPushTimeouts) {
  // A push that times out while the queue is full must retry, not drop the quote (Q1).
  BoundedMpscQueue<Quote> q(1);
  Stats stats;
  FeedConfig c = config("SRC_A", 1, 0.0, 2);
  c.poll_interval = 1ms;
  FeedHandler handler(c, q, stats);
  handler.start();
  ASSERT_TRUE(spin_until_for([&] { return q.waiting_producers() == 1; }));
  // Not a sleep for correctness: a correct handler passes whatever this wait is, even zero. The
  // wait only lets many 1 ms push_for timeouts pass, so a handler that drops on timeout is
  // caught. It is the one sleep in the suite (see the M6 review log).
  std::this_thread::sleep_for(50ms);
  std::vector<Quote> got;
  ASSERT_TRUE(drain_until(q, 2, got));
  ASSERT_TRUE(finishes(handler));
  handler.stop();
  EXPECT_EQ(stats.ingest.accepted.get(), 2U);
}

TEST(FeedHandlerTest, StopWhileBlockedOnFullQueue) {
  BoundedMpscQueue<Quote> q(1);
  Stats stats;
  FeedHandler handler(config("SRC_A", 1, 0.0, 0), q, stats); // No consumer at all.
  handler.start();
  ASSERT_TRUE(spin_until_for([&] { return q.waiting_producers() == 1; }));
  // Only push_for's slices can end this wait: nothing will ever pop (Q1).
  EXPECT_TRUE(stops_promptly(handler));
  EXPECT_EQ(handler.state(), FeedState::kStopped);
  EXPECT_EQ(stats.ingest.accepted.get(), 1U); // The blocked quote was dropped, never accepted.
  EXPECT_EQ(drain(q).size(), 1U);
}

TEST(FeedHandlerTest, ShutdownOrderDeliversBlockedQuote) {
  // §7: the handlers are stopped while the aggregator still pops. The test plays the aggregator.
  BoundedMpscQueue<Quote> q(1);
  Stats stats;
  FeedHandler handler(config("SRC_A", 1, 0.0, 0), q, stats);
  handler.start();
  ASSERT_TRUE(spin_until_for([&] { return q.waiting_producers() == 1; }));

  std::atomic<bool> returned{false};
  std::size_t popped = 0;
  {
    const JoiningThread stopper([&] {
      handler.stop();
      returned = true;
    });
    ASSERT_TRUE(spin_until_for([&] {
      popped += drain(q).size();
      return returned.load();
    }));
  }
  popped += drain(q).size();
  // Every accepted quote reached the consumer: nothing accepted is lost (FR-14).
  EXPECT_EQ(popped, stats.ingest.accepted.get());
  EXPECT_GE(popped, 1U);
}

TEST(FeedHandlerTest, StopWhileRunningFlatOut) {
  BoundedMpscQueue<Quote> q(1024);
  Stats stats;
  FeedHandler handler(config("SRC_A", 1, 0.1, 0), q, stats);
  std::atomic<bool> consuming{true};
  const JoiningThread consumer([&] {
    std::vector<Quote> batch;
    while (consuming) {
      q.pop_batch_for(batch, 512, 1ms);
    }
  });
  handler.start();
  ASSERT_TRUE(spin_until_for([&] { return handler.lines_generated() > 10'000; }));
  EXPECT_TRUE(stops_promptly(handler));
  consuming = false;
  EXPECT_EQ(handler.state(), FeedState::kStopped);
}

TEST(FeedHandlerTest, RateSpacesLinesOut) {
  // 50 lines at 1000 lines/s sleep 1 ms after each, so they take at least 50 ms. sleep_for
  // never returns early, so this lower bound holds on any machine; no upper bound is checked.
  BoundedMpscQueue<Quote> q(kBigQueue);
  Stats stats;
  FeedConfig c = config("SRC_A", 1, 0.0, 50);
  c.lines_per_second = 1000;
  FeedHandler handler(c, q, stats);
  const auto start = std::chrono::steady_clock::now();
  handler.start();
  ASSERT_TRUE(spin_until_for([&] { return handler.state() == FeedState::kFinished; }));
  EXPECT_GE(std::chrono::steady_clock::now() - start, 50ms);
  handler.stop();
  EXPECT_EQ(stats.ingest.accepted.get(), 50U);
}

TEST(FeedHandlerTest, ClosedQueueStopsHandler) {
  BoundedMpscQueue<Quote> q(4);
  Stats stats;
  FeedHandler handler(config("SRC_A", 1, 0.0, 0), q, stats);
  q.close();
  handler.start();
  ASSERT_TRUE(spin_until_for([&] { return handler.state() == FeedState::kStopped; }));
  handler.stop();
  EXPECT_EQ(stats.ingest.accepted.get(), 0U);
}

// ---------------------------------------------------------------------------------------------
// Lifecycle.

TEST(FeedHandlerLifecycle, StopWithoutStartIsNoOp) {
  BoundedMpscQueue<Quote> q(4);
  Stats stats;
  FeedHandler handler(config("SRC_A", 1, 0.0, 0), q, stats);
  handler.stop();
  EXPECT_EQ(handler.state(), FeedState::kIdle);
}

TEST(FeedHandlerLifecycle, StopTwice) {
  BoundedMpscQueue<Quote> q(kBigQueue);
  Stats stats;
  FeedHandler handler(config("SRC_A", 1, 0.0, 0), q, stats);
  handler.start();
  handler.stop();
  handler.stop();
  EXPECT_EQ(handler.state(), FeedState::kStopped);
}

TEST(FeedHandlerLifecycle, DestructorWhileRunningJoins) {
  BoundedMpscQueue<Quote> q(4);
  Stats stats;
  {
    FeedHandler handler(config("SRC_A", 1, 0.0, 0), q, stats);
    handler.start();
    ASSERT_TRUE(spin_until_for([&] { return q.waiting_producers() == 1; }));
  } // ~FeedHandler stops and joins; a hang here is caught by ctest's timeout.
  EXPECT_EQ(drain(q).size(), 4U);
}

TEST(FeedHandlerLifecycle, StartTwiceThrows) {
  BoundedMpscQueue<Quote> q(kBigQueue);
  Stats stats;
  FeedHandler handler(config("SRC_A", 1, 0.0, 10), q, stats);
  handler.start();
  EXPECT_THROW(handler.start(), std::logic_error);
}

TEST(FeedHandlerLifecycle, ConstructorRejectsBadSourceId) {
  BoundedMpscQueue<Quote> q(4);
  Stats stats;
  EXPECT_THROW(FeedHandler(config("SRC A", 1, 0.0, 0), q, stats), std::invalid_argument);
}

} // namespace
} // namespace mda
