// Application tests (requirements §6.6.4): the whole pipeline in the test process, on port 0.
#include "mda/core/book_log.hpp"
#include "mda/core/cli.hpp"
#include "mda/core/protocol.hpp"
#include "mda/core/quote_book.hpp"
#include "mda/core/stats.hpp"
#include "mda/engine/application.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <map>
#include <optional>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include <gtest/gtest.h>

#include "test_client.hpp"
#include "thread_helpers.hpp"

namespace mda {
namespace {

AppConfig base_config() {
  AppConfig c;
  c.sources = {"SRC_A", "SRC_B", "SRC_C"};
  c.instruments = {"EURUSD", "GBPUSD"};
  c.invalid_ratio = 0.05;
  c.seed = 42;
  c.port = 0;
  return c;
}

/// What a subscriber read until the publisher closed the connection.
struct Received {
  std::map<std::string, std::string> last_bbo; ///< Instrument -> its last BBO line.
  std::size_t lines = 0;
  bool eof = false;
  std::string error; ///< A broken invariant in the stream itself, e.g. seq going backwards.
};

/// "BBO,<seq>,<instrument>,..." -> the seq and instrument fields.
bool split_bbo(const std::string& line, std::uint64_t& seq, std::string& instrument) {
  const std::size_t a = line.find(',');
  const std::size_t b = line.find(',', a + 1);
  const std::size_t c = line.find(',', b + 1);
  if (line.rfind("BBO,", 0) != 0 || c == std::string::npos) {
    return false;
  }
  seq = std::stoull(line.substr(a + 1, b - a - 1));
  instrument = line.substr(b + 1, c - b - 1);
  return true;
}

/// Reads until EOF. Counts the OK replies in `oks` as they arrive, and checks that seq strictly
/// increases per instrument (each instrument is subscribed once, so no image is sent twice).
Received read_until_eof(test::TestClient& client, std::atomic<std::size_t>& oks) {
  Received r;
  std::map<std::string, std::uint64_t> last_seq;
  while (const std::optional<std::string> line = client.read_line()) {
    ++r.lines;
    if (line->rfind("OK SUBSCRIBE ", 0) == 0) {
      oks.fetch_add(1);
      continue;
    }
    std::uint64_t seq = 0;
    std::string instrument;
    if (!split_bbo(*line, seq, instrument)) {
      r.error = "unexpected line: " + *line;
      continue;
    }
    if (seq <= last_seq[instrument]) {
      r.error = "seq did not increase: " + *line;
    }
    last_seq[instrument] = seq;
    r.last_bbo[instrument] = *line;
  }
  r.eof = client.eof();
  return r;
}

/// The counter identities that hold after every clean shutdown (FR-14, DD-24).
::testing::AssertionResult counters_balance(const Stats& s) {
  const auto accepted = s.ingest.accepted.get();
  const auto processed = s.aggregation.processed.get();
  const auto emitted = s.aggregation.emitted.get();
  const auto published = s.aggregation.published.get();
  const auto conflated = s.aggregation.conflated.get();
  const auto received = s.publication.received.get();
  if (processed != accepted || received != published || emitted != published + conflated) {
    return ::testing::AssertionFailure()
           << "accepted=" << accepted << " processed=" << processed << " emitted=" << emitted
           << " published=" << published << " conflated=" << conflated << " received=" << received;
  }
  return ::testing::AssertionSuccess();
}

/// Every instrument's last BBO line equals the final view of the books.
::testing::AssertionResult saw_final_view(const Application& app, const AppConfig& config,
                                          const Received& r) {
  for (const std::string& instrument : config.instruments) {
    const QuoteBook* book = app.books().find(instrument);
    const std::optional<BestQuoteUpdate> current = book == nullptr ? std::nullopt : book->current();
    if (!current) {
      return ::testing::AssertionFailure() << instrument << ": no final view";
    }
    const auto it = r.last_bbo.find(instrument);
    std::string expected = format_bbo(*current);
    expected.pop_back(); // format_bbo ends the line with '\n'; read_line strips it.
    if (it == r.last_bbo.end() || it->second != expected) {
      return ::testing::AssertionFailure()
             << instrument << ": subscriber's last "
             << (it == r.last_bbo.end() ? std::string("<none>") : it->second) << ", final view "
             << expected;
    }
  }
  return ::testing::AssertionSuccess();
}

struct EndToEndCase {
  std::string name;
  std::uint64_t max_lines;
  std::uint32_t rate;
  std::size_t ingest_capacity;
  std::size_t publish_capacity;
};

std::ostream& operator<<(std::ostream& os, const EndToEndCase& c) {
  return os << c.name;
}

class EndToEnd : public ::testing::TestWithParam<EndToEndCase> {};

/// Starts `app`, subscribes one client to every instrument, waits until every source has made
/// its lines, stops the application and returns what the client read until EOF in `received`.
::testing::AssertionResult run_subscribed(Application& app, const AppConfig& config,
                                          Received& received) {
  app.start();
  test::TestClient client(app.port());
  for (const std::string& instrument : config.instruments) {
    if (!client.send("SUBSCRIBE " + instrument + "\n")) {
      return ::testing::AssertionFailure() << "send failed";
    }
  }
  std::atomic<std::size_t> oks{0};
  test::JoiningThread reader([&] { received = read_until_eof(client, oks); });

  // Both waits are on observable states; the deadline only turns a hang into a failure.
  if (!test::spin_until_for([&] { return oks.load() == config.instruments.size(); })) {
    return ::testing::AssertionFailure() << "the subscriptions were not confirmed";
  }
  if (!test::spin_until_for([&] { return app.feeds_done(); }, std::chrono::seconds(60))) {
    return ::testing::AssertionFailure() << "the sources did not finish";
  }
  app.stop();
  reader.join(); // The publisher closed the connection, so the reader has seen EOF.
  return ::testing::AssertionSuccess();
}

/// Every generated line was counted once, and the one client was never cut off.
::testing::AssertionResult every_line_counted(const Stats& s, std::uint64_t expected_lines) {
  std::uint64_t lines = s.ingest.accepted.get();
  for (std::size_t i = 1; i < kRejectReasonCount; ++i) {
    lines += s.ingest.rejected.at(i).get();
  }
  if (lines != expected_lines || s.publication.slow_clients.get() != 0 ||
      s.publication.clients.get() != 1) {
    return ::testing::AssertionFailure() << "lines=" << lines << " (expected " << expected_lines
                                         << ") slow_clients=" << s.publication.slow_clients.get()
                                         << " clients=" << s.publication.clients.get();
  }
  return ::testing::AssertionSuccess();
}

// Subscribe to every instrument, let every source make its lines, stop in the §7 order, then
// compare what the subscriber saw with the final view and check the counters.
TEST_P(EndToEnd, SubscriberEndsWithFinalView) {
  const EndToEndCase& c = GetParam();
  AppConfig config = base_config();
  config.max_lines = c.max_lines;
  config.rate = c.rate;
  config.ingest_capacity = c.ingest_capacity;
  config.publish_capacity = c.publish_capacity;

  Application app(config);
  Received received;
  ASSERT_TRUE(run_subscribed(app, config, received));
  EXPECT_TRUE(received.eof);
  EXPECT_EQ(received.error, "");
  EXPECT_TRUE(saw_final_view(app, config, received));
  EXPECT_TRUE(counters_balance(app.stats()));
  EXPECT_TRUE(every_line_counted(app.stats(), config.sources.size() * c.max_lines));
}

INSTANTIATE_TEST_SUITE_P(Rows, EndToEnd,
                         ::testing::Values(
                             // Unpaced, default queues.
                             EndToEndCase{"Default", 500, 0, 65536, 16384},
                             // Backpressure on ingest and conflation on publish.
                             EndToEndCase{"TinyQueues", 500, 0, 1, 1},
                             // The demo setting: a rate per source.
                             EndToEndCase{"Paced", 100, 2000, 65536, 16384}),
                         [](const auto& info) { return info.param.name; });

struct StopCase {
  std::string name;
  std::size_t ingest_capacity;
  std::size_t publish_capacity;
};

std::ostream& operator<<(std::ostream& os, const StopCase& c) {
  return os << c.name;
}

class StopBeforeFeedsFinish : public ::testing::TestWithParam<StopCase> {};

// The sources never finish by themselves (max_lines 0), so stop() runs while quotes are in
// flight. With queues of size 1 the aggregator still has updates to flush when the feeds have
// been joined, so the publisher must still be draining the ring at that point (§7).
TEST_P(StopBeforeFeedsFinish, CountersBalance) {
  AppConfig config = base_config();
  config.ingest_capacity = GetParam().ingest_capacity;
  config.publish_capacity = GetParam().publish_capacity;
  Application app(config);
  app.start();
  ASSERT_TRUE(test::spin_until_for([&] { return app.stats().aggregation.emitted.get() > 100; }));
  app.stop();
  EXPECT_FALSE(app.feeds_done());
  EXPECT_TRUE(counters_balance(app.stats()));
}

INSTANTIATE_TEST_SUITE_P(Rows, StopBeforeFeedsFinish,
                         ::testing::Values(StopCase{"DefaultQueues", 65536, 16384},
                                           StopCase{"TinyQueues", 1, 1}),
                         [](const auto& info) { return info.param.name; });

TEST(Application, StopIsIdempotentAndSafeWithoutStart) {
  {
    Application never_started(base_config());
    never_started.stop();
    never_started.stop();
  } // The destructor stops again.
  Application app(base_config());
  app.start();
  app.stop();
  app.stop();
  EXPECT_TRUE(counters_balance(app.stats()));
}

TEST(Application, BusyPortThrowsBeforeAnyThread) {
  const Application first(base_config());
  AppConfig config = base_config();
  config.port = first.port();
  EXPECT_THROW(const Application second(config), std::system_error);
}

TEST(Application, SpoofSourceThrows) {
  AppConfig config = base_config();
  config.sources = {"SRC_A", "SPOOF"};
  EXPECT_THROW(const Application app(config), std::invalid_argument);
}

// --- The book log (DD-25) ---------------------------------------------------------------

/// `text` split at every " | ".
std::vector<std::string> split_fields(const std::string& text) {
  std::vector<std::string> fields;
  std::size_t start = 0;
  for (std::size_t bar = text.find(" | "); bar != std::string::npos;
       bar = text.find(" | ", start)) {
    fields.push_back(text.substr(start, bar - start));
    start = bar + 3;
  }
  fields.push_back(text.substr(start));
  return fields;
}

/// Recomputes the best from the quotes listed in one book-log line: the best bid must be the
/// highest listed bid and belong to the named source, the best ask the lowest listed ask, and
/// "crossed" must appear exactly when the best bid is above the best ask (FR-6).
::testing::AssertionResult best_is_correct(const std::string& line) {
  const std::vector<std::string> f = split_fields(line);
  if (f.size() < 3) {
    return ::testing::AssertionFailure() << "too few fields: " << line;
  }
  std::map<std::string, std::pair<double, double>> quotes; // source -> bid/ask
  double max_bid = 0.0;
  double min_ask = 0.0;
  for (std::size_t i = 1; i + 1 < f.size(); ++i) {
    std::istringstream in(f[i]);
    std::string source;
    double bid = 0.0;
    double ask = 0.0;
    char slash = 0;
    in >> source >> bid >> slash >> ask;
    quotes[source] = {bid, ask};
    max_bid = i == 1 ? bid : std::max(max_bid, bid);
    min_ask = i == 1 ? ask : std::min(min_ask, ask);
  }
  std::istringstream best(f.back()); // "best bid P SRC, best ask P SRC[, crossed]"
  std::string word;
  std::string bid_src;
  std::string ask_src;
  double bid = 0.0;
  double ask = 0.0;
  best >> word >> word >> bid >> bid_src >> word >> word >> ask >> ask_src;
  bid_src.pop_back(); // The ',' after the bid's source.
  if (!ask_src.empty() && ask_src.back() == ',') {
    ask_src.pop_back(); // Followed by " crossed".
  }
  const bool crossed = f.back().find(", crossed") != std::string::npos;
  if (bid != max_bid || quotes[bid_src].first != bid || ask != min_ask ||
      quotes[ask_src].second != ask || crossed != (bid > ask)) {
    return ::testing::AssertionFailure() << "wrong best: " << line;
  }
  return ::testing::AssertionSuccess();
}

/// Every line has a correct best; the line count matches `processed`, the `changed` lines
/// `emitted`; the last line per instrument shows the final view.
::testing::AssertionResult book_log_is_correct(const std::string& path, const Application& app) {
  std::ifstream in(path);
  std::uint64_t lines = 0;
  std::uint64_t changed = 0;
  std::map<std::string, std::string> last_best; // instrument -> last "best bid ..." field
  for (std::string line; std::getline(in, line);) {
    ++lines;
    if (const ::testing::AssertionResult r = best_is_correct(line); !r) {
      return r;
    }
    std::istringstream header(line);
    std::string seq;
    std::string instrument;
    std::string status;
    header >> seq >> instrument >> status;
    changed += status == "changed" ? 1 : 0;
    last_best[instrument] = split_fields(line).back();
  }
  const Stats& s = app.stats();
  if (lines != s.aggregation.processed.get() || changed != s.aggregation.emitted.get()) {
    return ::testing::AssertionFailure()
           << lines << " lines, " << changed << " changed; processed "
           << s.aggregation.processed.get() << ", emitted " << s.aggregation.emitted.get();
  }
  for (const auto& [instrument, best] : last_best) {
    const QuoteBook* book = app.books().find(instrument);
    std::string expected = split_fields(format_book(*book, ApplyStatus::BestUnchanged, "")).back();
    expected.pop_back(); // '\n'
    if (best != expected) {
      return ::testing::AssertionFailure()
             << instrument << ": last " << best << ", final " << expected;
    }
  }
  return ::testing::AssertionSuccess();
}

TEST(BookLog, EveryLineHasTheCorrectBest) {
  AppConfig config = base_config();
  config.max_lines = 300;
  config.book_log = ::testing::TempDir() + "mda_book_log_test.log";
  Application app(config);
  app.start();
  ASSERT_TRUE(test::spin_until_for([&] { return app.feeds_done(); }, std::chrono::seconds(60)));
  app.stop();
  EXPECT_GT(app.stats().aggregation.processed.get(), 0U);
  EXPECT_TRUE(book_log_is_correct(config.book_log, app));
}

/// Lines of the book log that show a crossed book.
std::size_t crossed_lines(const std::string& path) {
  std::ifstream in(path);
  std::size_t n = 0;
  for (std::string line; std::getline(in, line);) {
    n += line.find(", crossed") != std::string::npos ? 1 : 0;
  }
  return n;
}

/// One run with `--crossed-pct pct`: the book log is correct, and has crossed lines exactly when
/// pct > 0.
::testing::AssertionResult crossed_pct_run(std::uint32_t pct) {
  AppConfig config = base_config();
  config.max_lines = 300;
  config.crossed_pct = pct;
  config.book_log = ::testing::TempDir() + "mda_book_log_crossed_test.log";
  Application app(config);
  app.start();
  if (!test::spin_until_for([&] { return app.feeds_done(); }, std::chrono::seconds(60))) {
    return ::testing::AssertionFailure() << "feeds did not finish";
  }
  app.stop();
  if (const ::testing::AssertionResult r = book_log_is_correct(config.book_log, app); !r) {
    return r;
  }
  const std::size_t crossed = crossed_lines(config.book_log);
  if ((pct == 0) != (crossed == 0)) {
    return ::testing::AssertionFailure() << crossed << " crossed lines at " << pct << "%";
  }
  return ::testing::AssertionSuccess();
}

/// --crossed-pct 0 gives no crossed book; 30 and 100 give some, each with a correct best. At
/// 100 only the alternating directions cross (DD-30).
TEST(BookLog, CrossedPctControlsCrossedBooks) {
  EXPECT_TRUE(crossed_pct_run(0));
  EXPECT_TRUE(crossed_pct_run(30));
  EXPECT_TRUE(crossed_pct_run(100));
}

TEST(BookLog, UnwritablePathThrows) {
  AppConfig config = base_config();
  config.book_log = "/nonexistent-dir/book.log";
  EXPECT_THROW(const Application app(config), std::runtime_error);
}

} // namespace
} // namespace mda
