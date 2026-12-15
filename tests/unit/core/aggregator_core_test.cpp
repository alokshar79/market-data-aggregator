#include "mda/core/aggregator_core.hpp"
#include "mda/core/quote.hpp"
#include "mda/core/quote_book.hpp"
#include "mda/core/stats.hpp"
#include "mda/queue/spsc_ring.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

// AggregatorCore driven directly, with no threads (requirements §6.3.5). The publish ring is a
// real SpscRing of capacity 1 or 2, drained by the test thread, so conflation and publish order
// are deterministic.

namespace mda {
namespace {

Quote q(std::string source, std::string instrument, double bid, double offer, std::int64_t ts) {
  Quote quote;
  quote.source = std::move(source);
  quote.instrument = std::move(instrument);
  quote.bid = bid;
  quote.offer = offer;
  quote.ts_ns = ts;
  quote.recv_ns = ts;
  return quote;
}

/// The fields of a published update that a subscriber would check.
struct Out {
  std::string instrument;
  std::uint64_t seq;
  double bid;
  std::string bid_src;
  double offer;
  std::string offer_src;
};

/// The aggregation counters and the pending-queue size after a step.
struct Counts {
  std::uint64_t processed;
  std::uint64_t out_of_order;
  std::uint64_t emitted;
  std::uint64_t published;
  std::uint64_t conflated;
  std::size_t pending;
};

enum class Op : std::uint8_t {
  Batch, ///< process(quotes); then the counters must equal `after`.
  Pop,   ///< Drain the ring; it must hold exactly `popped`, in that order.
  Flush, ///< flush() must accept `flushed` updates; then the counters must equal `after`.
};

struct Step {
  Op op;
  std::vector<Quote> quotes;
  std::vector<Out> popped;
  std::size_t flushed;
  Counts after;
};

Step batch(std::vector<Quote> quotes, Counts after) {
  return {Op::Batch, std::move(quotes), {}, 0, after};
}
Step pop(std::vector<Out> popped) {
  return {Op::Pop, {}, std::move(popped), 0, {}};
}
Step flush(std::size_t flushed, Counts after) {
  return {Op::Flush, {}, {}, flushed, after};
}

struct CoreCase {
  std::string name;
  std::size_t ring_capacity;
  std::vector<Step> steps;
};

std::ostream& operator<<(std::ostream& os, const CoreCase& c) {
  return os << c.name;
}

std::ostream& operator<<(std::ostream& os, const Out& o) {
  return os << o.instrument << " seq=" << o.seq << ' ' << o.bid << '(' << o.bid_src << ")/"
            << o.offer << '(' << o.offer_src << ')';
}

Out out_of(const BestQuoteUpdate& u) {
  return {u.instrument, u.seq, u.bid, u.bid_src, u.offer, u.offer_src};
}

bool operator==(const Out& a, const Out& b) {
  return a.instrument == b.instrument && a.seq == b.seq && a.bid == b.bid &&
         a.bid_src == b.bid_src && a.offer == b.offer && a.offer_src == b.offer_src;
}

Counts counts_of(const Stats& stats, const AggregatorCore& core) {
  const auto& s = stats.aggregation;
  return {s.processed.get(), s.out_of_order.get(), s.emitted.get(),
          s.published.get(), s.conflated.get(),    core.pending_size()};
}

bool operator==(const Counts& a, const Counts& b) {
  return a.processed == b.processed && a.out_of_order == b.out_of_order && a.emitted == b.emitted &&
         a.published == b.published && a.conflated == b.conflated && a.pending == b.pending;
}

std::ostream& operator<<(std::ostream& os, const Counts& c) {
  return os << "processed=" << c.processed << " out_of_order=" << c.out_of_order
            << " emitted=" << c.emitted << " published=" << c.published
            << " conflated=" << c.conflated << " pending=" << c.pending;
}

::testing::AssertionResult counts_match(const Stats& stats, const AggregatorCore& core,
                                        const Counts& expected) {
  const Counts got = counts_of(stats, core);
  if (!(got == expected)) {
    return ::testing::AssertionFailure() << "counts " << got << ", expected " << expected;
  }
  return ::testing::AssertionSuccess();
}

/// Checked after every step: every emitted update is published, conflated away or pending.
::testing::AssertionResult invariant_holds(const Stats& stats, const AggregatorCore& core) {
  const Counts c = counts_of(stats, core);
  if (c.emitted != c.published + c.conflated + c.pending) {
    return ::testing::AssertionFailure() << "emitted != published + conflated + pending: " << c;
  }
  return ::testing::AssertionSuccess();
}

::testing::AssertionResult ring_holds(SpscRing<BestQuoteUpdate>& ring,
                                      const std::vector<Out>& expected) {
  std::vector<Out> got;
  BestQuoteUpdate u;
  while (ring.try_pop(u)) {
    got.push_back(out_of(u));
  }
  if (got != expected) {
    auto failure = ::testing::AssertionFailure() << "ring held [";
    for (const Out& o : got) {
      failure << ' ' << o << ';';
    }
    failure << " ], expected [";
    for (const Out& o : expected) {
      failure << ' ' << o << ';';
    }
    return failure << " ]";
  }
  return ::testing::AssertionSuccess();
}

::testing::AssertionResult run_step(Step step, AggregatorCore& core, const Stats& stats,
                                    SpscRing<BestQuoteUpdate>& ring) {
  const auto push = [&ring](BestQuoteUpdate& u) { return ring.try_push(u); };
  switch (step.op) {
  case Op::Batch:
    core.process(step.quotes, push);
    return counts_match(stats, core, step.after);
  case Op::Pop:
    return ring_holds(ring, step.popped);
  case Op::Flush: {
    const std::size_t accepted = core.flush(push);
    if (accepted != step.flushed) {
      return ::testing::AssertionFailure()
             << "flush accepted " << accepted << ", expected " << step.flushed;
    }
    return counts_match(stats, core, step.after);
  }
  }
  return ::testing::AssertionFailure() << "unknown op";
}

class AggregatorCoreScenario : public ::testing::TestWithParam<CoreCase> {};

TEST_P(AggregatorCoreScenario, PublishesInOrder) {
  Stats stats;
  AggregatorCore core(stats);
  SpscRing<BestQuoteUpdate> ring(GetParam().ring_capacity);
  const auto& steps = GetParam().steps;
  for (std::size_t i = 0; i < steps.size(); ++i) {
    EXPECT_TRUE(run_step(steps[i], core, stats, ring)) << "step " << i + 1;
    EXPECT_TRUE(invariant_holds(stats, core)) << "step " << i + 1;
  }
}

const std::string E = "EURUSD";
const std::string G = "GBPUSD";
const std::string U = "USDJPY";

const std::vector<CoreCase> kCases = {
    {"FirstQuoteEmitsSeq1",
     2,
     {batch({q("A", E, 1.0841, 1.0846, 100)}, {1, 0, 1, 1, 0, 0}),
      pop({{E, 1, 1.0841, "A", 1.0846, "A"}})}},

    // FR-7: B is worse on both sides, so the best is unchanged and nothing is emitted.
    {"WorseQuoteFromAnotherSourceEmitsNothing",
     2,
     {batch({q("A", E, 1.0841, 1.0846, 100), q("B", E, 1.0840, 1.0847, 110)}, {2, 0, 1, 1, 0, 0}),
      pop({{E, 1, 1.0841, "A", 1.0846, "A"}})}},

    // DD-18: A holds both sides on a tie (DD-16). When A moves away, B takes both sides at the
    // same prices: only the source changed, and that is an update.
    {"SourceChangeAtSamePriceEmits",
     2,
     {batch({q("A", E, 1.0841, 1.0846, 100), q("B", E, 1.0841, 1.0846, 110)}, {2, 0, 1, 1, 0, 0}),
      pop({{E, 1, 1.0841, "A", 1.0846, "A"}}),
      batch({q("A", E, 1.0839, 1.0848, 120)}, {3, 0, 2, 2, 0, 0}),
      pop({{E, 2, 1.0841, "B", 1.0846, "B"}})}},

    // V-7: older than the stored quote is dropped and counted; an equal timestamp replaces.
    {"OutOfOrderDroppedAndCounted",
     2,
     {batch({q("A", E, 1.0841, 1.0846, 100)}, {1, 0, 1, 1, 0, 0}),
      pop({{E, 1, 1.0841, "A", 1.0846, "A"}}),
      batch({q("A", E, 1.0850, 1.0855, 90)}, {2, 1, 1, 1, 0, 0}), pop({}),
      batch({q("A", E, 1.0842, 1.0847, 100)}, {3, 1, 2, 2, 0, 0}),
      pop({{E, 2, 1.0842, "A", 1.0847, "A"}})}},

    {"QuotesInOneBatchApplyInOrder",
     2,
     {batch({q("A", E, 1.0841, 1.0846, 100), q("A", E, 1.0842, 1.0847, 110)}, {2, 0, 2, 2, 0, 0}),
      pop({{E, 1, 1.0841, "A", 1.0846, "A"}, {E, 2, 1.0842, "A", 1.0847, "A"}})}},

    // §6.1 example. Steps 1-6 bring EURUSD to seq 6 and GBPUSD to seq 2 (conflating on the
    // way: E2..E5 and G1 are replaced in place). Step 7 fills the ring with USDJPY. Then
    // EURUSD(7), GBPUSD(3), EURUSD(8) arrive: pending is [EURUSD->8, GBPUSD->3] and the ring
    // receives EURUSD seq 8, then GBPUSD seq 3. A subscriber sees EURUSD jump from 6 to 8.
    {"SpecExample_6_1",
     1,
     {batch({q("A", E, 1.01, 1.10, 1), q("A", E, 1.02, 1.10, 2), q("A", E, 1.03, 1.10, 3),
             q("A", E, 1.04, 1.10, 4), q("A", E, 1.05, 1.10, 5), q("A", E, 1.06, 1.10, 6),
             q("A", G, 1.21, 1.30, 1), q("A", G, 1.22, 1.30, 2)},
            {8, 0, 8, 1, 5, 2}),
      pop({{E, 1, 1.01, "A", 1.10, "A"}}), flush(1, {8, 0, 8, 2, 5, 1}),
      pop({{E, 6, 1.06, "A", 1.10, "A"}}), flush(1, {8, 0, 8, 3, 5, 0}),
      pop({{G, 2, 1.22, "A", 1.30, "A"}}), batch({q("A", U, 150.1, 150.2, 1)}, {9, 0, 9, 4, 5, 0}),
      batch({q("A", E, 1.07, 1.10, 7), q("A", G, 1.23, 1.30, 3), q("A", E, 1.08, 1.10, 8)},
            {12, 0, 12, 4, 6, 2}),
      pop({{U, 1, 150.1, "A", 150.2, "A"}}), flush(1, {12, 0, 12, 5, 6, 1}),
      pop({{E, 8, 1.08, "A", 1.10, "A"}}), flush(1, {12, 0, 12, 6, 6, 0}),
      pop({{G, 3, 1.23, "A", 1.30, "A"}})}},

    // Rule 1: the ring has a free slot when the GBPUSD update is computed, but EURUSD is
    // pending, so EURUSD takes the slot and GBPUSD waits behind it.
    {"NewUpdateDoesNotOvertakePending",
     1,
     {batch({q("A", U, 150.1, 150.2, 1), q("A", E, 1.0841, 1.0846, 1)}, {2, 0, 2, 1, 0, 1}),
      pop({{U, 1, 150.1, "A", 150.2, "A"}}),
      batch({q("A", G, 1.2701, 1.2705, 1)}, {3, 0, 3, 2, 0, 1}),
      pop({{E, 1, 1.0841, "A", 1.0846, "A"}}), flush(1, {3, 0, 3, 3, 0, 0}),
      pop({{G, 1, 1.2701, "A", 1.2705, "A"}})}},

    // Rule 3: a batch that emits nothing still moves the backlog once the ring has space.
    {"PendingFlushedByBatchWithoutUpdates",
     1,
     {batch({q("A", U, 150.1, 150.2, 1), q("A", E, 1.0841, 1.0846, 1)}, {2, 0, 2, 1, 0, 1}),
      pop({{U, 1, 150.1, "A", 150.2, "A"}}),
      batch({q("B", E, 1.0800, 1.0900, 2)}, {3, 0, 2, 2, 0, 0}),
      pop({{E, 1, 1.0841, "A", 1.0846, "A"}})}},

    // Rule 3(c), core half: flush() moves nothing while the ring is full, then the front.
    {"FlushOnlyWhenRingHasSpace",
     1,
     {batch({q("A", U, 150.1, 150.2, 1), q("A", E, 1.0841, 1.0846, 1)}, {2, 0, 2, 1, 0, 1}),
      flush(0, {2, 0, 2, 1, 0, 1}), pop({{U, 1, 150.1, "A", 150.2, "A"}}),
      flush(1, {2, 0, 2, 2, 0, 0}), pop({{E, 1, 1.0841, "A", 1.0846, "A"}})}},

    {"EmptyBatchOnlyFlushes",
     1,
     {batch({q("A", U, 150.1, 150.2, 1), q("A", E, 1.0841, 1.0846, 1)}, {2, 0, 2, 1, 0, 1}),
      pop({{U, 1, 150.1, "A", 150.2, "A"}}), batch({}, {2, 0, 2, 2, 0, 0}),
      pop({{E, 1, 1.0841, "A", 1.0846, "A"}})}},
};

INSTANTIATE_TEST_SUITE_P(Table, AggregatorCoreScenario, ::testing::ValuesIn(kCases),
                         [](const ::testing::TestParamInfo<CoreCase>& info) {
                           return info.param.name;
                         });

// ---------------------------------------------------------------------------------------------
// A scripted ring: try_push answers from a list, so the ring can gain space in the middle of a
// batch, as it does when the publisher drains it concurrently. With a real ring and one thread
// that cannot happen: after the before-batch flush, anything still pending means the ring is
// full, so an update that skipped the pending queue would be refused anyway.

struct ScriptedRing {
  std::deque<bool> answers;          ///< Next answers; refuses once they run out.
  std::vector<std::string> accepted; ///< Instruments accepted, in order.

  bool try_push(BestQuoteUpdate& u) {
    const bool ok = !answers.empty() && answers.front();
    if (!answers.empty()) {
      answers.pop_front();
    }
    if (ok) {
      accepted.push_back(std::move(u.instrument));
    }
    return ok;
  }
};

/// Leaves one EURUSD update pending: the ring refuses every push.
void make_eurusd_pending(AggregatorCore& core, ScriptedRing& ring) {
  std::vector<Quote> b = {q("A", E, 1.0841, 1.0846, 1)};
  core.process(b, [&ring](BestQuoteUpdate& u) { return ring.try_push(u); });
}

// Rule 1: space appears after the before-batch flush. The GBPUSD update must still go behind
// EURUSD. Calls: before-batch flush (EURUSD: refused), publish's flush (EURUSD: accepted),
// GBPUSD (accepted).
TEST(AggregatorCoreScriptedRing, NewUpdateDoesNotOvertakeWhenSpaceAppearsMidBatch) {
  Stats stats;
  AggregatorCore core(stats);
  ScriptedRing ring;
  make_eurusd_pending(core, ring);
  ring.answers = {false, true, true};
  std::vector<Quote> b = {q("A", G, 1.2701, 1.2705, 1)};
  core.process(b, [&ring](BestQuoteUpdate& u) { return ring.try_push(u); });
  EXPECT_EQ(ring.accepted, (std::vector<std::string>{E, G}));
  EXPECT_FALSE(core.has_pending());
}

// Rule 3(b): space appears after the before-batch flush, and the batch emits nothing. Only the
// after-batch flush can move EURUSD.
TEST(AggregatorCoreScriptedRing, AfterBatchFlushUsesSpaceFreedDuringBatch) {
  Stats stats;
  AggregatorCore core(stats);
  ScriptedRing ring;
  make_eurusd_pending(core, ring);
  ring.answers = {false, true};
  std::vector<Quote> b = {q("B", E, 1.0800, 1.0900, 2)}; // Worse on both sides: no update.
  core.process(b, [&ring](BestQuoteUpdate& u) { return ring.try_push(u); });
  EXPECT_EQ(ring.accepted, (std::vector<std::string>{E}));
  EXPECT_EQ(stats.aggregation.published.get(), 1U);
}

// The book log (DD-25): the observer sees every quote of the batch, in order, with its book
// already updated and what apply() did, and the publishing is unchanged.
TEST(AggregatorCoreObserver, SeesEveryAppliedQuote) {
  Stats stats;
  AggregatorCore core(stats);
  std::vector<std::string> seen;
  core.set_book_observer(
      [&seen](const QuoteBook& book, ApplyStatus status, std::string_view source) {
        seen.push_back(std::string(source) + ' ' + book.instrument() + ' ' +
                       std::to_string(static_cast<int>(status)) + ' ' +
                       std::to_string(book.source_count()));
      });
  std::vector<BestQuoteUpdate> published;
  std::vector<Quote> b = {q("A", E, 1.0841, 1.0846, 5), q("B", E, 1.0800, 1.0900, 5),
                          q("A", E, 1.0842, 1.0846, 4), q("B", G, 1.2701, 1.2705, 1)};
  core.process(b, [&published](BestQuoteUpdate& u) {
    published.push_back(u);
    return true;
  });
  EXPECT_EQ(seen, (std::vector<std::string>{"A EURUSD 0 1", "B EURUSD 1 2", "A EURUSD 2 2",
                                            "B GBPUSD 0 1"}));
  EXPECT_EQ(published.size(), 2U);
  EXPECT_EQ(stats.aggregation.processed.get(), 4U);
}

} // namespace
} // namespace mda
