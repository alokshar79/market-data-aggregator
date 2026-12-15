#include "mda/core/protocol.hpp"
#include "mda/core/quote.hpp"
#include "mda/core/stats.hpp"
#include "mda/engine/publisher.hpp"
#include "mda/queue/spsc_ring.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <ostream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "test_client.hpp"
#include "thread_helpers.hpp"

// The publisher thread with a real ring and real loopback sockets on port 0 (requirements
// §6.5.6). The test thread is the ring's producer. No sleeps: ordering comes from the protocol.
// - After "OK SUBSCRIBE X" the subscription exists, so anything pushed later reaches the client.
// - Before a SNAPSHOT the test spins until Stats::publication.received has counted the pushes.
//   The publisher caches an update before it counts it, and handles the SNAPSHOT later on the
//   same thread, so the cache is up to date.
// Every wait has a 10 s deadline that fails the test rather than hanging it.

namespace mda {
namespace {

using test::JoiningThread;
using test::spin_until_for;
using test::TestClient;

constexpr std::size_t kRing = 1024;

BestQuoteUpdate update(const std::string& instrument, std::uint64_t seq) {
  BestQuoteUpdate u;
  u.seq = seq;
  u.instrument = instrument;
  u.bid = 1.0 + (0.001 * static_cast<double>(seq));
  u.bid_src = "SRC_A";
  u.offer = u.bid + 0.0001;
  u.offer_src = "SRC_B";
  u.ts_ns = static_cast<std::int64_t>(seq);
  return u;
}

/// The line a client reads for `u`: format_bbo without the '\n'.
std::string line_of(const BestQuoteUpdate& u) {
  std::string line = format_bbo(u);
  line.pop_back();
  return line;
}

/// Pushes into the ring, retrying while it is full (the publisher drains it).
bool push(SpscRing<BestQuoteUpdate>& ring, BestQuoteUpdate u) {
  return spin_until_for([&] { return ring.try_push(u); });
}

/// The `seq` of a BBO line, or 0 if the line is not one.
std::uint64_t seq_of(const std::string& line) {
  if (line.rfind("BBO,", 0) != 0) {
    return 0;
  }
  return std::stoull(line.substr(4, line.find(',', 4) - 4));
}

/// A started publisher on port 0 with its ring and stats.
struct Running {
  explicit Running(std::size_t ring_capacity = kRing)
      : ring(ring_capacity)
      , publisher(ring, stats, 0) {
    publisher.start();
  }
  /// Pushes `u` and waits until the publisher has drained it: cached and sent to subscribers.
  bool push_and_wait(const BestQuoteUpdate& u) {
    const std::uint64_t target = stats.publication.received.get() + 1;
    return push(ring, u) &&
           spin_until_for([&] { return stats.publication.received.get() >= target; });
  }
  bool push_all_and_wait(const std::vector<BestQuoteUpdate>& updates) {
    return std::all_of(updates.begin(), updates.end(),
                       [this](const BestQuoteUpdate& u) { return push_and_wait(u); });
  }
  Stats stats;
  SpscRing<BestQuoteUpdate> ring;
  Publisher publisher;
};

/// Reads lines on its own thread until EOF, so a fast client never falls behind.
class Collector {
public:
  explicit Collector(std::uint16_t port)
      : client_(port) {}
  TestClient& client() { return client_; }
  void start() {
    thread_ = std::make_unique<JoiningThread>([this] {
      while (std::optional<std::string> line = client_.read_line()) {
        const std::scoped_lock lock(mutex_);
        lines_.push_back(std::move(*line));
        count_.store(lines_.size());
      }
      done_.store(true);
    });
  }
  std::size_t count() const { return count_.load(); }
  bool done() const { return done_.load(); }
  std::vector<std::string> join() {
    thread_->join();
    return lines_;
  }

private:
  TestClient client_;
  std::mutex mutex_;
  std::vector<std::string> lines_;
  std::atomic<std::size_t> count_{0};
  std::atomic<bool> done_{false};
  std::unique_ptr<JoiningThread> thread_;
};

/// Checks that `lines` are BBO lines with seq first, first + 1, ..., last.
::testing::AssertionResult consecutive(const std::vector<std::string>& lines, std::uint64_t first,
                                       std::uint64_t last) {
  if (lines.size() != last - first + 1) {
    return ::testing::AssertionFailure()
           << "got " << lines.size() << " lines, expected " << (last - first + 1);
  }
  for (std::size_t i = 0; i < lines.size(); ++i) {
    if (seq_of(lines[i]) != first + i) {
      return ::testing::AssertionFailure() << "line " << i << " is '" << lines[i] << "'";
    }
  }
  return ::testing::AssertionSuccess();
}

/// Reads one line per entry of `expected` and compares them in order.
::testing::AssertionResult reads(TestClient& client, const std::vector<std::string>& expected) {
  for (std::size_t i = 0; i < expected.size(); ++i) {
    const std::string got = client.read_line().value_or("<no line>");
    if (got != expected[i]) {
      return ::testing::AssertionFailure()
             << "line " << i << ": got '" << got << "', expected '" << expected[i] << "'";
    }
  }
  return ::testing::AssertionSuccess();
}

/// Sends `command` and reads the expected reply lines.
::testing::AssertionResult ask(TestClient& client, const std::string& command,
                               const std::vector<std::string>& expected) {
  if (!client.send(command)) {
    return ::testing::AssertionFailure() << "send failed: " << command;
  }
  return reads(client, expected);
}

// --- SNAPSHOT (FR-16) ---------------------------------------------------------------------

struct SnapshotRow {
  std::string name;
  std::vector<BestQuoteUpdate> pushed;
  std::vector<std::string> requests; ///< Sent one after the other on one connection.
  std::vector<std::string> replies;  ///< Expected, one per request.
};

std::ostream& operator<<(std::ostream& os, const SnapshotRow& r) {
  return os << r.name;
}

class SnapshotTest : public ::testing::TestWithParam<SnapshotRow> {};

TEST_P(SnapshotTest, Replies) {
  const SnapshotRow& r = GetParam();
  Running p;
  for (const BestQuoteUpdate& u : r.pushed) {
    ASSERT_TRUE(p.push_and_wait(u));
  }
  TestClient client(p.publisher.port());
  for (std::size_t i = 0; i < r.requests.size(); ++i) {
    EXPECT_TRUE(ask(client, r.requests[i] + "\n", {r.replies[i]}));
  }
}

const std::vector<SnapshotRow> kSnapshotRows = {
    {"KnownInstrument", {update("EURUSD", 1)}, {"SNAPSHOT EURUSD"}, {line_of(update("EURUSD", 1))}},
    {"UnknownInstrument", {update("EURUSD", 1)}, {"SNAPSHOT USDJPY"}, {"ERR unknown USDJPY"}},
    {"NothingPublishedYet", {}, {"SNAPSHOT EURUSD"}, {"ERR unknown EURUSD"}},
    {"LatestOfSeveralUpdates",
     {update("EURUSD", 1), update("GBPUSD", 1), update("EURUSD", 2)},
     {"SNAPSHOT EURUSD"},
     {line_of(update("EURUSD", 2))}},
    {"ConnectionStaysOpen",
     {update("EURUSD", 1), update("GBPUSD", 4)},
     {"SNAPSHOT EURUSD", "SNAPSHOT USDJPY", "SNAPSHOT GBPUSD"},
     {line_of(update("EURUSD", 1)), "ERR unknown USDJPY", line_of(update("GBPUSD", 4))}},
    {"CrLfLineEnding",
     {update("EURUSD", 1)},
     {"SNAPSHOT EURUSD\r"},
     {line_of(update("EURUSD", 1))}},
    {"EmptyLinesIgnored",
     {update("EURUSD", 1)},
     {"\n\nSNAPSHOT EURUSD"},
     {line_of(update("EURUSD", 1))}},
};

INSTANTIATE_TEST_SUITE_P(Table, SnapshotTest, ::testing::ValuesIn(kSnapshotRows),
                         [](const auto& info) { return info.param.name; });

// --- SUBSCRIBE (FR-11) --------------------------------------------------------------------

TEST(Publisher, SubscribeGivesImageThenOnlyItsUpdates) {
  Running p;
  ASSERT_TRUE(p.push_and_wait(update("EURUSD", 1)));
  TestClient client(p.publisher.port());
  // OK, then the image.
  EXPECT_TRUE(
      ask(client, "SUBSCRIBE EURUSD\n", {"OK SUBSCRIBE EURUSD", line_of(update("EURUSD", 1))}));
  for (const BestQuoteUpdate& u :
       {update("GBPUSD", 1), update("EURUSD", 2), update("GBPUSD", 2), update("EURUSD", 3)}) {
    ASSERT_TRUE(push(p.ring, u));
  }
  EXPECT_TRUE(reads(client, {line_of(update("EURUSD", 2)), line_of(update("EURUSD", 3))}));
  // A fence: the reply comes after anything already sent, so no GBPUSD line was in between,
  // and the subscribed connection still takes commands.
  EXPECT_TRUE(ask(client, "SNAPSHOT GBPUSD\n", {line_of(update("GBPUSD", 2))}));
}

TEST(Publisher, SubscribeBeforeInstrumentExists) {
  Running p;
  TestClient client(p.publisher.port());
  EXPECT_TRUE(ask(client, "SUBSCRIBE USDJPY\n", {"OK SUBSCRIBE USDJPY"}));
  ASSERT_TRUE(push(p.ring, update("USDJPY", 1)));
  EXPECT_TRUE(reads(client, {line_of(update("USDJPY", 1))})); // No image came before it.
}

TEST(Publisher, SubscribeTwiceGivesOneStream) {
  Running p;
  ASSERT_TRUE(p.push_and_wait(update("EURUSD", 1)));
  TestClient client(p.publisher.port());
  const std::string image = line_of(update("EURUSD", 1));
  EXPECT_TRUE(ask(client, "SUBSCRIBE EURUSD\nSUBSCRIBE EURUSD\n",
                  {"OK SUBSCRIBE EURUSD", image, "OK SUBSCRIBE EURUSD", image})); // Q4
  ASSERT_TRUE(p.push_and_wait(update("EURUSD", 2)));
  // The update once, then the fence's reply: it was not sent twice.
  EXPECT_TRUE(
      ask(client, "SNAPSHOT USDJPY\n", {line_of(update("EURUSD", 2)), "ERR unknown USDJPY"}));
}

TEST(Publisher, SeveralClientsAndInstruments) {
  Running p;
  TestClient a(p.publisher.port());
  TestClient b(p.publisher.port());
  EXPECT_TRUE(ask(a, "SUBSCRIBE EURUSD\n", {"OK SUBSCRIBE EURUSD"}));
  EXPECT_TRUE(ask(b, "SUBSCRIBE EURUSD\nSUBSCRIBE GBPUSD\n",
                  {"OK SUBSCRIBE EURUSD", "OK SUBSCRIBE GBPUSD"}));
  const std::vector<BestQuoteUpdate> updates = {update("EURUSD", 1), update("GBPUSD", 1),
                                                update("USDJPY", 1), update("EURUSD", 2)};
  ASSERT_TRUE(p.push_all_and_wait(updates));
  // Each client's updates, then a fence's reply: nothing else (no USDJPY) was sent.
  EXPECT_TRUE(
      ask(a, "SNAPSHOT NONE\n", {line_of(updates[0]), line_of(updates[3]), "ERR unknown NONE"}));
  EXPECT_TRUE(
      ask(b, "SNAPSHOT NONE\n",
          {line_of(updates[0]), line_of(updates[1]), line_of(updates[3]), "ERR unknown NONE"}));
  EXPECT_EQ(p.stats.publication.clients.get(), 2U);
}

// --- Input handling -----------------------------------------------------------------------

TEST(Publisher, BadCommandKeepsConnection) {
  Running p;
  ASSERT_TRUE(p.push_and_wait(update("EURUSD", 1)));
  TestClient client(p.publisher.port());
  EXPECT_TRUE(ask(client, "HELLO\n", {"ERR bad command"}));
  EXPECT_TRUE(ask(client, "SUBSCRIBE EUR/USD\n", {"ERR bad command"})); // Breaks V-2 (Q3).
  EXPECT_TRUE(ask(client, "SNAPSHOT EURUSD\n", {line_of(update("EURUSD", 1))}));
}

TEST(Publisher, CommandsSplitAndJoined) {
  Running p;
  ASSERT_TRUE(p.push_and_wait(update("EURUSD", 1)));
  TestClient client(p.publisher.port());
  // Two commands in one send.
  EXPECT_TRUE(ask(client, "SNAPSHOT EURUSD\nSNAPSHOT GBPUSD\n",
                  {line_of(update("EURUSD", 1)), "ERR unknown GBPUSD"}));
  // A command split across reads. The first send ends mid-line ("SNAP"). Its reply proves the
  // publisher has read that whole chunk, tail included, before the rest is sent, so the second
  // read must complete the kept tail. (Two plain sends could arrive merged and prove nothing.)
  EXPECT_TRUE(ask(client, "SNAPSHOT GBPUSD\nSNAP", {"ERR unknown GBPUSD"}));
  EXPECT_TRUE(ask(client, "SHOT EURUSD\n", {line_of(update("EURUSD", 1))}));
}

TEST(Publisher, TooLongLineDisconnects) {
  const Running p;
  TestClient client(p.publisher.port());
  ASSERT_TRUE(client.send(std::string(Publisher::kMaxCommandLength + 1, 'A'))); // No '\n'.
  EXPECT_TRUE(client.wait_closed());
}

TEST(Publisher, ClientThatLeftIsDropped) {
  Running p;
  {
    TestClient gone(p.publisher.port());
    EXPECT_TRUE(ask(gone, "SUBSCRIBE EURUSD\n", {"OK SUBSCRIBE EURUSD"}));
  } // Closed here, while subscribed.
  std::vector<BestQuoteUpdate> updates;
  for (std::uint64_t seq = 1; seq <= 20; ++seq) {
    updates.push_back(update("EURUSD", seq));
  }
  ASSERT_TRUE(p.push_all_and_wait(updates));
  // Still alive (no SIGPIPE) and serving.
  TestClient next(p.publisher.port());
  EXPECT_TRUE(ask(next, "SNAPSHOT EURUSD\n", {line_of(update("EURUSD", 20))}));
}

// --- Slow consumer (FR-11, NFR-4) ---------------------------------------------------------

/// Pushes EURUSD updates with seq first..last, keeping `reader` within 256 lines of the pushes
/// so its own buffers cannot fill however slowly its thread runs (e.g. under TSAN).
bool push_paced(SpscRing<BestQuoteUpdate>& ring, const Collector& reader, std::uint64_t first,
                std::uint64_t last) {
  for (std::uint64_t seq = first; seq <= last; ++seq) {
    if (!push(ring, update("EURUSD", seq)) ||
        !spin_until_for([&] { return reader.count() + 256 >= seq; })) {
      return false;
    }
  }
  return true;
}

/// Pushes EURUSD updates with seq 1, 2, ... until the publisher has cut off a slow client, and
/// returns the last seq pushed (0 on failure).
std::uint64_t push_until_slow_client_dropped(Running& p, const Collector& fast) {
  std::uint64_t seq = 0;
  while (p.stats.publication.slow_clients.get() == 0) {
    ++seq;
    if (seq > 10'000'000 || !push_paced(p.ring, fast, seq, seq)) {
      return 0;
    }
  }
  return seq;
}

TEST(Publisher, SlowClientDisconnectedOthersKeepReceiving) {
  Running p;
  TestClient slow(p.publisher.port(), 4096); // Small receive buffer; it never reads updates.
  EXPECT_TRUE(ask(slow, "SUBSCRIBE EURUSD\n", {"OK SUBSCRIBE EURUSD"}));
  Collector fast(p.publisher.port());
  EXPECT_TRUE(ask(fast.client(), "SUBSCRIBE EURUSD\n", {"OK SUBSCRIBE EURUSD"}));
  fast.start();

  const std::uint64_t last = push_until_slow_client_dropped(p, fast);
  ASSERT_NE(last, 0U) << "the slow client was never disconnected";
  const std::uint64_t marker = last + 1;
  ASSERT_TRUE(push(p.ring, update("EURUSD", marker)));
  ASSERT_TRUE(spin_until_for([&] { return fast.count() >= marker; }));
  EXPECT_TRUE(slow.wait_closed()); // Its buffered lines, then EOF or a reset.

  p.publisher.stop(); // The ring is not closed: stop() ends the thread (Q1), clients see EOF.
  EXPECT_TRUE(consecutive(fast.join(), 1, marker)); // Every update, in order, no gap.
  EXPECT_EQ(p.stats.publication.slow_clients.get(), 1U);
}

// --- Shutdown (§6.2.2, §7) ----------------------------------------------------------------

TEST(Publisher, ShutdownDrainsRingUntilClosed) {
  constexpr std::uint64_t kUpdates = 10'000;
  Running p(16); // A small ring: the test often finds it full.
  Collector subscriber(p.publisher.port());
  EXPECT_TRUE(ask(subscriber.client(), "SUBSCRIBE EURUSD\n", {"OK SUBSCRIBE EURUSD"}));
  subscriber.start();
  ASSERT_TRUE(push_paced(p.ring, subscriber, 1, kUpdates));
  p.ring.close(); // As the aggregator does after its last push.

  // The thread ends by itself: the client sees EOF before stop() is called.
  ASSERT_TRUE(spin_until_for([&] { return subscriber.done(); }));
  p.publisher.stop();
  EXPECT_TRUE(consecutive(subscriber.join(), 1, kUpdates));
  EXPECT_EQ(p.stats.publication.received.get(), kUpdates);
}

TEST(Publisher, StopWithOpenRingReturns) {
  Running p;
  TestClient client(p.publisher.port());
  ASSERT_TRUE(spin_until_for([&] { return p.stats.publication.clients.get() == 1; }));
  p.publisher.stop(); // The ring was never closed (Q1).
  EXPECT_TRUE(client.wait_closed());
}

// --- Lifecycle ----------------------------------------------------------------------------

TEST(PublisherLifecycle, StopWithoutStart) {
  Stats stats;
  SpscRing<BestQuoteUpdate> ring(kRing);
  Publisher publisher(ring, stats, 0);
  publisher.stop();
  EXPECT_NE(publisher.port(), 0);
}

TEST(PublisherLifecycle, StopTwice) {
  Running p;
  p.publisher.stop();
  p.publisher.stop();
}

TEST(PublisherLifecycle, DestructorWhileRunningJoins) {
  const Running p; // Destroyed while its thread polls: ~Publisher stops and joins.
  EXPECT_NE(p.publisher.port(), 0);
}

TEST(PublisherLifecycle, StartTwiceThrows) {
  Running p;
  EXPECT_THROW(p.publisher.start(), std::logic_error);
}

TEST(PublisherLifecycle, PortInUseThrowsFromConstructor) {
  const Running first;
  Stats stats;
  SpscRing<BestQuoteUpdate> ring(kRing);
  EXPECT_THROW(Publisher(ring, stats, first.publisher.port()), std::system_error);
}

} // namespace
} // namespace mda
