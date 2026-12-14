#include "mda/core/quote.hpp"
#include "mda/core/stats.hpp"
#include "mda/engine/aggregator.hpp"
#include "mda/queue/bounded_mpsc_queue.hpp"
#include "mda/queue/spsc_ring.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "thread_helpers.hpp"

// The aggregator thread with the real queues (requirements §6.3.5). No test sleeps: each waits
// for an observable condition, and spin_until_for turns a hang into a failure after 10 s.

namespace mda {
namespace {

using test::JoiningThread;
using test::spin_until_for;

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

/// Pops one update, waiting until the aggregator has pushed it.
::testing::AssertionResult pops(SpscRing<BestQuoteUpdate>& ring, const std::string& instrument) {
  BestQuoteUpdate u;
  if (!spin_until_for([&] { return ring.try_pop(u); })) {
    return ::testing::AssertionFailure() << "no update arrived for " << instrument;
  }
  if (u.instrument != instrument) {
    return ::testing::AssertionFailure() << "got " << u.instrument << ", expected " << instrument;
  }
  return ::testing::AssertionSuccess();
}

// ---------------------------------------------------------------------------------------------
// Stress: producers, the aggregator and a consumer all run; close drains everything.

constexpr std::size_t kProducers = 4;
constexpr std::int64_t kQuotesPerProducer = 20'000;
const std::array<std::string, 3> kInstruments = {"EURUSD", "GBPUSD", "USDJPY"};

/// What the consumer saw, read after it has been joined.
struct Received {
  std::map<std::string, BestQuoteUpdate> last; ///< Last update per instrument.
  std::uint64_t count = 0;
  std::string error; ///< First seq violation, if any.
};

/// Drains the ring with the §6.2.2 termination rule: read closed() before the last drain.
void consume(SpscRing<BestQuoteUpdate>& ring, Received& r) {
  BestQuoteUpdate u;
  for (;;) {
    const bool closed = ring.closed();
    std::size_t drained = 0;
    while (ring.try_pop(u)) {
      ++drained;
      ++r.count;
      const auto it = r.last.find(u.instrument);
      if (it != r.last.end() && u.seq <= it->second.seq && r.error.empty()) {
        r.error = u.instrument + ": seq " + std::to_string(u.seq) + " after " +
                  std::to_string(it->second.seq);
      }
      r.last[u.instrument] = u;
    }
    if (closed && drained == 0) {
      return;
    }
    if (drained == 0) {
      std::this_thread::yield();
    }
  }
}

/// Producer p is source "S<p>". Its prices rise with i and differ between sources, so every
/// source's last quote per instrument is known and there are no price ties. Returns that last
/// quote per instrument (index into kInstruments).
std::array<Quote, 3> produce(BoundedMpscQueue<Quote>& in, std::size_t p, bool& all_pushed) {
  std::array<Quote, 3> last{};
  all_pushed = true;
  for (std::int64_t i = 0; i < kQuotesPerProducer; ++i) {
    const auto k = static_cast<std::size_t>(i) % kInstruments.size();
    const double bid = 1.0 + static_cast<double>(k) + (1e-6 * static_cast<double>(i)) +
                       (1e-7 * static_cast<double>(p));
    Quote quote = q("S" + std::to_string(p), kInstruments.at(k), bid, bid + 0.01, i + 1);
    last.at(k) = quote;
    all_pushed = in.push(std::move(quote)) && all_pushed;
  }
  return last;
}

::testing::AssertionResult
final_images_match(const Received& r, const Aggregator& agg,
                   const std::array<std::array<Quote, 3>, kProducers>& last_pushed) {
  for (std::size_t k = 0; k < kInstruments.size(); ++k) {
    const std::string& instrument = kInstruments.at(k);
    double best_bid = 0.0;
    double best_offer = 1e9;
    for (const auto& per_source : last_pushed) {
      best_bid = std::max(best_bid, per_source.at(k).bid);
      best_offer = std::min(best_offer, per_source.at(k).offer);
    }
    const auto it = r.last.find(instrument);
    const QuoteBook* book = agg.core().books().find(instrument);
    if (it == r.last.end() || book == nullptr) {
      return ::testing::AssertionFailure() << "nothing published for " << instrument;
    }
    const BestQuoteUpdate& u = it->second;
    if (u.bid != best_bid || u.offer != best_offer || u.seq != book->seq()) {
      return ::testing::AssertionFailure()
             << instrument << ": last update " << u.bid << '/' << u.offer << " seq " << u.seq
             << ", expected " << best_bid << '/' << best_offer << " seq " << book->seq();
    }
  }
  return ::testing::AssertionSuccess();
}

/// The queues, the stats and the aggregator of one test. The aggregator is the last member, so
/// it is destroyed (stopped and joined) before the queues it uses.
struct Rig {
  Rig(std::size_t in_capacity, std::size_t ring_capacity)
      : in(in_capacity)
      , ring(ring_capacity)
      , agg(in, ring, stats) {}

  BoundedMpscQueue<Quote> in;
  SpscRing<BestQuoteUpdate> ring;
  Stats stats;
  Aggregator agg;
};

/// Everything the stress run produced, read after every thread has been joined.
struct StressRun {
  Received received;
  std::array<std::array<Quote, 3>, kProducers> last_pushed{};
  std::array<bool, kProducers> all_pushed{};
};

void run_stress(Rig& rig, StressRun& run) {
  rig.agg.start();
  JoiningThread consumer([&] { consume(rig.ring, run.received); });
  {
    std::vector<JoiningThread> producers;
    producers.reserve(kProducers);
    for (std::size_t p = 0; p < kProducers; ++p) {
      producers.emplace_back(
          [&, p] { run.last_pushed.at(p) = produce(rig.in, p, run.all_pushed.at(p)); });
    }
  } // Joins the producers.
  rig.agg.stop(); // Closes the ingest queue, drains it, flushes pending, closes the ring.
  consumer.join();
}

/// Every pushed quote was processed and every emitted update was published or conflated.
::testing::AssertionResult counters_add_up(const Stats& stats, const Received& received) {
  const auto& s = stats.aggregation;
  const std::uint64_t pushed = kProducers * static_cast<std::uint64_t>(kQuotesPerProducer);
  if (s.processed.get() != pushed || s.out_of_order.get() != 0 ||
      s.emitted.get() != s.published.get() + s.conflated.get() ||
      received.count != s.published.get()) {
    return ::testing::AssertionFailure()
           << "processed=" << s.processed.get() << " (pushed " << pushed
           << ") out_of_order=" << s.out_of_order.get() << " emitted=" << s.emitted.get()
           << " published=" << s.published.get() << " conflated=" << s.conflated.get()
           << " received=" << received.count;
  }
  return ::testing::AssertionSuccess();
}

TEST(AggregatorThread, DrainsEverythingOnClose) {
  // Small queues: producers block, updates wait in the pending queue and conflate, and the
  // shutdown flush has work to do.
  Rig rig(64, 8);
  StressRun run;
  run_stress(rig, run);

  EXPECT_TRUE(std::all_of(run.all_pushed.begin(), run.all_pushed.end(), [](bool b) { return b; }));
  EXPECT_TRUE(rig.ring.closed());
  EXPECT_TRUE(run.received.error.empty()) << run.received.error;
  EXPECT_TRUE(counters_add_up(rig.stats, run.received));
  EXPECT_FALSE(rig.agg.core().has_pending());
  EXPECT_TRUE(final_images_match(run.received, rig.agg, run.last_pushed));
}

// ---------------------------------------------------------------------------------------------
// The 1 ms timeout (§6.1 rule 3c) and the shutdown flush (rule 6), with a ring of capacity 1
// and the test thread as the only consumer.

/// Pushes one quote per instrument, starts the aggregator and waits until it has processed them
/// all in one batch. They are pushed before start(), so the first pop_batch takes them together,
/// and the queue is never empty before that batch: consumer_waiting() can only become true once
/// the batch has been processed. The first update fills the ring; the others are pending.
::testing::AssertionResult start_with_pending(Rig& rig,
                                              const std::vector<std::string>& instruments) {
  double price = 1.0;
  for (const std::string& instrument : instruments) {
    if (!rig.in.push(q("A", instrument, price, price + 0.01, 1))) {
      return ::testing::AssertionFailure() << "push failed";
    }
    price += 1.0;
  }
  rig.agg.start();
  if (!spin_until_for([&] { return rig.in.consumer_waiting(); })) {
    return ::testing::AssertionFailure() << "the aggregator never waited";
  }
  return ::testing::AssertionSuccess();
}

TEST(AggregatorThread, TimeoutFlushesPendingWithoutNewQuotes) {
  Rig rig(16, 1);
  ASSERT_TRUE(start_with_pending(rig, {"EURUSD", "GBPUSD"}));
  // Safe to read mid-run: the batch's counter adds happen before the aggregator locks the
  // queue mutex to wait, and consumer_waiting() reads under that mutex.
  EXPECT_EQ(rig.stats.aggregation.published.get(), 1U);

  // Free the slot and push nothing more: no quote arrives and close() is not called, so only
  // the timed wait can move GBPUSD into the ring.
  EXPECT_TRUE(pops(rig.ring, "EURUSD"));
  EXPECT_TRUE(pops(rig.ring, "GBPUSD"));
  EXPECT_FALSE(rig.ring.closed());

  rig.agg.stop();
  EXPECT_TRUE(rig.ring.closed());
  // Read after the join: the counter is added after try_push, so a consumer can see an update
  // before it is counted.
  EXPECT_EQ(rig.stats.aggregation.published.get(), 2U);
}

/// Pops the updates in this order. After the first pop the ring must still be open: it holds at
/// most one update, so at least one is still pending.
::testing::AssertionResult pops_in_order_before_close(SpscRing<BestQuoteUpdate>& ring,
                                                      const std::vector<std::string>& instruments) {
  for (std::size_t i = 0; i < instruments.size(); ++i) {
    auto popped = pops(ring, instruments[i]);
    if (!popped) {
      return popped << " (update " << i + 1 << ')';
    }
    if (i == 0 && ring.closed()) {
      return ::testing::AssertionFailure() << "ring closed while updates were still pending";
    }
  }
  return ::testing::AssertionSuccess();
}

TEST(AggregatorThread, CloseFlushesPendingBeforeClosingRing) {
  Rig rig(16, 1);
  ASSERT_TRUE(start_with_pending(rig, {"EURUSD", "GBPUSD", "USDJPY"}));

  // stop() cannot return until the test makes room for both pending updates.
  JoiningThread stopper([&] { rig.agg.stop(); });
  EXPECT_TRUE(pops_in_order_before_close(rig.ring, {"EURUSD", "GBPUSD", "USDJPY"}));
  stopper.join();

  EXPECT_TRUE(rig.ring.closed());
  BestQuoteUpdate u;
  EXPECT_FALSE(rig.ring.try_pop(u));
  EXPECT_EQ(rig.stats.aggregation.published.get(), 3U);
}

// ---------------------------------------------------------------------------------------------
// Lifecycle

TEST(AggregatorLifecycle, StopWithoutStartDoesNothing) {
  Rig rig(4, 1);
  rig.agg.stop();
  EXPECT_TRUE(rig.in.push(q("A", "EURUSD", 1.0, 1.1, 1))); // The ingest queue is still open.
  EXPECT_FALSE(rig.ring.closed());
}

TEST(AggregatorLifecycle, StopTwiceIsHarmless) {
  Rig rig(4, 1);
  rig.agg.start();
  rig.agg.stop();
  rig.agg.stop();
  EXPECT_TRUE(rig.ring.closed());
}

TEST(AggregatorLifecycle, StartTwiceThrows) {
  Rig rig(4, 1);
  rig.agg.start();
  EXPECT_THROW(rig.agg.start(), std::logic_error);
}

TEST(AggregatorLifecycle, DestructorStopsThreadBlockedOnEmptyQueue) {
  BoundedMpscQueue<Quote> in(4);
  SpscRing<BestQuoteUpdate> ring(1);
  Stats stats;
  {
    Aggregator agg(in, ring, stats);
    agg.start();
    ASSERT_TRUE(spin_until_for([&] { return in.consumer_waiting(); })); // Blocked in pop_batch.
  } // The destructor closes the ingest queue and joins; a hang here fails at ctest's timeout.
  EXPECT_TRUE(ring.closed());
  EXPECT_FALSE(in.push(q("A", "EURUSD", 1.0, 1.1, 1)));
}

} // namespace
} // namespace mda
