#include "mda/core/pending_publish_queue.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

namespace mda {
namespace {

BestQuoteUpdate update(const std::string& instrument, std::uint64_t seq) {
  BestQuoteUpdate u;
  u.seq = seq;
  u.instrument = instrument;
  u.bid = 1.0;
  u.bid_src = "SRC_BID_" + instrument; // Long enough to defeat the small-string optimisation
  u.offer = 2.0;                       // on some libraries; moved-from strings would be empty.
  u.offer_src = "SRC_OFFER_" + instrument;
  return u;
}

using Received = std::vector<std::pair<std::string, std::uint64_t>>;

/// Stand-in for the M4 SPSC ring: accepts updates until `capacity` have been received in total.
/// Raise `capacity` to simulate the publisher freeing space.
struct FakeRing {
  explicit FakeRing(std::size_t cap)
      : capacity(cap) {}

  std::size_t capacity;
  std::size_t refused = 0;
  std::vector<BestQuoteUpdate> received;

  auto sink() {
    return [this](BestQuoteUpdate& u) {
      if (received.size() >= capacity) {
        ++refused;
        return false;
      }
      received.push_back(std::move(u)); // Moves only on success, as the contract allows.
      return true;
    };
  }

  Received ids() const {
    Received out;
    for (const auto& u : received) {
      out.emplace_back(u.instrument, u.seq);
    }
    return out;
  }
};

TEST(PendingPublishQueue, StartsEmpty) {
  PendingPublishQueue q;
  EXPECT_TRUE(q.empty());
  EXPECT_EQ(q.size(), 0U);
  FakeRing ring{10};
  EXPECT_EQ(q.flush(ring.sink()), 0U);
  EXPECT_EQ(ring.refused, 0U); // Flushing an empty queue does not touch the ring.
}

TEST(PendingPublishQueue, FlushEmptiesInFifoOrder) {
  PendingPublishQueue q;
  EXPECT_FALSE(q.push(update("EURUSD", 1)));
  EXPECT_FALSE(q.push(update("GBPUSD", 1)));
  EXPECT_FALSE(q.push(update("USDJPY", 1)));
  EXPECT_EQ(q.size(), 3U);

  FakeRing ring{10};
  EXPECT_EQ(q.flush(ring.sink()), 3U);
  EXPECT_EQ(ring.ids(), (Received{{"EURUSD", 1}, {"GBPUSD", 1}, {"USDJPY", 1}}));
  EXPECT_TRUE(q.empty());
}

// The example in requirements §6.1.
TEST(PendingPublishQueue, Section61Example) {
  PendingPublishQueue q;
  FakeRing ring{0}; // Ring full.
  EXPECT_FALSE(q.publish(update("EURUSD", 7), ring.sink()));
  EXPECT_FALSE(q.publish(update("GBPUSD", 3), ring.sink()));
  EXPECT_TRUE(q.publish(update("EURUSD", 8), ring.sink())); // Conflates EURUSD 7.
  EXPECT_EQ(q.size(), 2U);

  ring.capacity = 10; // Space frees.
  EXPECT_EQ(q.flush(ring.sink()), 2U);
  EXPECT_EQ(ring.ids(), (Received{{"EURUSD", 8}, {"GBPUSD", 3}}));
}

TEST(PendingPublishQueue, ConflationReplacesValueInPlace) {
  PendingPublishQueue q;
  q.push(update("EURUSD", 1));
  BestQuoteUpdate newer = update("EURUSD", 2);
  newer.bid = 1.5;
  newer.bid_src = "SRC_NEWER";
  EXPECT_TRUE(q.push(newer));
  EXPECT_EQ(q.size(), 1U);

  FakeRing ring{10};
  q.flush(ring.sink());
  ASSERT_EQ(ring.received.size(), 1U);
  EXPECT_EQ(ring.received[0].seq, 2U);
  EXPECT_EQ(ring.received[0].bid, 1.5);
  EXPECT_EQ(ring.received[0].bid_src, "SRC_NEWER");
}

TEST(PendingPublishQueue, AtMostOneEntryPerInstrument) {
  PendingPublishQueue q;
  for (std::uint64_t seq = 1; seq <= 100; ++seq) {
    q.push(update("EURUSD", seq));
    q.push(update("GBPUSD", seq));
  }
  EXPECT_EQ(q.size(), 2U);
}

TEST(PendingPublishQueue, FlushStopsAtFirstFailureAndResumes) {
  PendingPublishQueue q;
  q.push(update("A", 1));
  q.push(update("B", 1));
  q.push(update("C", 1));

  FakeRing ring{1};
  EXPECT_EQ(q.flush(ring.sink()), 1U);
  EXPECT_EQ(ring.refused, 1U); // Stopped at B; C was not tried.
  EXPECT_EQ(q.size(), 2U);

  ring.capacity = 3;
  EXPECT_EQ(q.flush(ring.sink()), 2U);
  EXPECT_EQ(ring.ids(), (Received{{"A", 1}, {"B", 1}, {"C", 1}}));
  EXPECT_TRUE(q.empty());
}

TEST(PendingPublishQueue, FlushWithFullRingLosesNothing) {
  PendingPublishQueue q;
  q.push(update("A", 1));
  q.push(update("B", 1));
  FakeRing ring{0};
  EXPECT_EQ(q.flush(ring.sink()), 0U);
  EXPECT_EQ(q.flush(ring.sink()), 0U);
  EXPECT_EQ(q.size(), 2U);
}

TEST(PendingPublishQueue, RefusedUpdateIsNotConsumed) {
  PendingPublishQueue q;
  q.push(update("EURUSD", 1));
  // A sink that looks at the update and refuses it must leave it intact.
  q.flush([](BestQuoteUpdate& u) {
    EXPECT_EQ(u.bid_src, "SRC_BID_EURUSD");
    return false;
  });

  FakeRing ring{10};
  q.flush(ring.sink());
  ASSERT_EQ(ring.received.size(), 1U);
  EXPECT_EQ(ring.received[0].instrument, "EURUSD");
  EXPECT_EQ(ring.received[0].bid_src, "SRC_BID_EURUSD");
  EXPECT_EQ(ring.received[0].offer_src, "SRC_OFFER_EURUSD");
}

TEST(PendingPublishQueue, ReaddedAfterFlushGoesToBack) {
  PendingPublishQueue q;
  q.push(update("A", 1));
  q.push(update("B", 1));
  FakeRing ring{1};
  q.flush(ring.sink());                 // A leaves; B is pending.
  EXPECT_FALSE(q.push(update("A", 2))); // A new slot, not a conflation.

  ring.capacity = 3;
  q.flush(ring.sink());
  EXPECT_EQ(ring.ids(), (Received{{"A", 1}, {"B", 1}, {"A", 2}}));
}

TEST(PendingPublishQueue, BusyInstrumentKeepsItsSlot) {
  PendingPublishQueue q;
  q.push(update("BUSY", 1));
  q.push(update("QUIET", 1));
  for (std::uint64_t seq = 2; seq <= 50; ++seq) {
    EXPECT_TRUE(q.push(update("BUSY", seq)));
  }
  FakeRing ring{1};
  q.flush(ring.sink());
  EXPECT_EQ(ring.ids(), (Received{{"BUSY", 50}})); // Still first, with its latest value.
}

TEST(PendingPublishQueue, PublishGoesDirectWhenNothingPending) {
  PendingPublishQueue q;
  FakeRing ring{10};
  EXPECT_FALSE(q.publish(update("EURUSD", 1), ring.sink()));
  EXPECT_TRUE(q.empty());
  EXPECT_EQ(ring.ids(), (Received{{"EURUSD", 1}}));
}

TEST(PendingPublishQueue, PublishQueuesWhenRingFull) {
  PendingPublishQueue q;
  FakeRing ring{0};
  EXPECT_FALSE(q.publish(update("EURUSD", 1), ring.sink()));
  EXPECT_EQ(q.size(), 1U);
  EXPECT_TRUE(ring.received.empty());
}

TEST(PendingPublishQueue, PublishNeverOvertakesPending) {
  PendingPublishQueue q;
  q.push(update("A", 1));
  q.push(update("B", 1));
  FakeRing ring{1}; // Room for exactly one more.
  EXPECT_FALSE(q.publish(update("C", 1), ring.sink()));
  // The free slot went to the oldest pending update; C queued behind B.
  EXPECT_EQ(ring.ids(), (Received{{"A", 1}}));
  EXPECT_EQ(q.size(), 2U);

  ring.capacity = 10;
  EXPECT_FALSE(q.publish(update("D", 1), ring.sink()));
  EXPECT_EQ(ring.ids(), (Received{{"A", 1}, {"B", 1}, {"C", 1}, {"D", 1}}));
  EXPECT_TRUE(q.empty());
}

TEST(PendingPublishQueue, PublishConflatesPendingInstrument) {
  PendingPublishQueue q;
  q.push(update("A", 1));
  q.push(update("B", 1));
  FakeRing ring{0};
  EXPECT_TRUE(q.publish(update("B", 2), ring.sink()));
  ring.capacity = 10;
  q.flush(ring.sink());
  EXPECT_EQ(ring.ids(), (Received{{"A", 1}, {"B", 2}})); // Gap in B's seq is visible.
}

} // namespace
} // namespace mda
