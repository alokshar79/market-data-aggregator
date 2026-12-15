#include "mda/core/protocol.hpp"
#include "mda/core/quote_book.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

namespace mda {
namespace {

constexpr const char* kInstrument = "EURUSD";
constexpr std::int64_t kRecvOffset = 7; ///< recv_ns = ts_ns + 7, so both fields are checked.

/// One quote fed to the book.
struct Input {
  std::string source;
  double bid;
  double offer;
  std::int64_t ts;
};

/// What apply() must return for that quote. The price fields are checked only for BestChanged.
struct Expect {
  ApplyStatus status = ApplyStatus::BestUnchanged;
  double bid = 0.0;
  std::string bid_src;
  double offer = 0.0;
  std::string offer_src;
  std::uint64_t seq = 0;
  bool crossed = false;
};

Expect changed(double bid, std::string bid_src, double offer, std::string offer_src,
               std::uint64_t seq, bool crossed = false) {
  return {
      ApplyStatus::BestChanged, bid, std::move(bid_src), offer, std::move(offer_src), seq, crossed};
}
Expect status_only(ApplyStatus status) {
  Expect e;
  e.status = status;
  return e;
}
const Expect kUnchanged = status_only(ApplyStatus::BestUnchanged);
const Expect kOutOfOrder = status_only(ApplyStatus::OutOfOrder);

struct Step {
  Input in;
  Expect out;
};

struct BookCase {
  std::string name;
  std::vector<Step> steps;
};

std::ostream& operator<<(std::ostream& os, const BookCase& c) {
  return os << c.name;
}

Quote make_quote(const Input& in) {
  Quote q;
  q.source = in.source;
  q.instrument = kInstrument;
  q.bid = in.bid;
  q.offer = in.offer;
  q.ts_ns = in.ts;
  q.recv_ns = in.ts + kRecvOffset;
  return q;
}

/// Checks one apply() result against the expectation. `last_seq` is the seq of the last emitted
/// update before this step; the book's seq() must only move when an update is emitted.
::testing::AssertionResult matches(const ApplyResult& r, const QuoteBook& book, const Step& step,
                                   std::uint64_t last_seq) {
  const Expect& e = step.out;
  if (r.status != e.status) {
    return ::testing::AssertionFailure() << "status " << static_cast<int>(r.status) << ", expected "
                                         << static_cast<int>(e.status);
  }
  if (e.status != ApplyStatus::BestChanged) {
    if (r.update.has_value()) {
      return ::testing::AssertionFailure() << "unexpected update";
    }
    if (book.seq() != last_seq) {
      return ::testing::AssertionFailure() << "seq moved to " << book.seq() << " without update";
    }
    return ::testing::AssertionSuccess();
  }
  if (!r.update.has_value()) {
    return ::testing::AssertionFailure() << "no update";
  }
  const BestQuoteUpdate u = r.update.value_or(BestQuoteUpdate{});
  if (u.instrument != kInstrument || u.bid != e.bid || u.bid_src != e.bid_src ||
      u.offer != e.offer || u.offer_src != e.offer_src || u.crossed != e.crossed ||
      u.seq != e.seq || book.seq() != e.seq) {
    return ::testing::AssertionFailure()
           << "got " << u.bid << '(' << u.bid_src << ")/" << u.offer << '(' << u.offer_src
           << ") crossed=" << u.crossed << " seq=" << u.seq << " book.seq=" << book.seq()
           << ", expected " << e.bid << '(' << e.bid_src << ")/" << e.offer << '(' << e.offer_src
           << ") crossed=" << e.crossed << " seq=" << e.seq;
  }
  // DD-15: both timestamps come from the triggering quote, not from the best quotes.
  if (u.ts_ns != step.in.ts || u.recv_ns != step.in.ts + kRecvOffset) {
    return ::testing::AssertionFailure()
           << "timestamps " << u.ts_ns << '/' << u.recv_ns << " are not the triggering quote's";
  }
  return ::testing::AssertionSuccess();
}

class QuoteBookScenario : public ::testing::TestWithParam<BookCase> {};

/// current() is the last emitted update, or nothing before the first one (DD-24 Q3).
::testing::AssertionResult current_is(const QuoteBook& book,
                                      const std::optional<BestQuoteUpdate>& last) {
  const std::optional<BestQuoteUpdate> now = book.current();
  if (now.has_value() != last.has_value()) {
    return ::testing::AssertionFailure() << "current() has_value=" << now.has_value();
  }
  if (!last.has_value()) {
    return ::testing::AssertionSuccess();
  }
  const std::string got = format_bbo(now.value_or(BestQuoteUpdate{}));
  const std::string want = format_bbo(last.value_or(BestQuoteUpdate{}));
  if (got != want ||
      now.value_or(BestQuoteUpdate{}).recv_ns != last.value_or(BestQuoteUpdate{}).recv_ns) {
    return ::testing::AssertionFailure() << "current() " << got << ", last emitted " << want;
  }
  return ::testing::AssertionSuccess();
}

TEST_P(QuoteBookScenario, EmitsExpectedUpdates) {
  QuoteBook book(kInstrument);
  std::uint64_t last_seq = 0;
  std::optional<BestQuoteUpdate> last_update;
  const auto& steps = GetParam().steps;
  EXPECT_TRUE(current_is(book, last_update)) << "before any step";
  for (std::size_t i = 0; i < steps.size(); ++i) {
    const ApplyResult r = book.apply(make_quote(steps[i].in));
    EXPECT_TRUE(matches(r, book, steps[i], last_seq)) << "step " << i + 1;
    if (r.update.has_value()) {
      last_update = r.update;
    }
    EXPECT_TRUE(current_is(book, last_update)) << "step " << i + 1;
    last_seq = book.seq();
  }
}

// Prices are EURUSD-like. Comments give the book state where it helps.
const std::vector<BookCase> kCases = {
    // FR-5, FR-6, FR-7: basics.
    {"FirstQuoteCreatesBest", {{{"A", 1.0841, 1.0846, 100}, changed(1.0841, "A", 1.0846, "A", 1)}}},
    {"HigherBidFromOtherSourceTakesBestBid",
     {{{"A", 1.0841, 1.0846, 100}, changed(1.0841, "A", 1.0846, "A", 1)},
      {{"B", 1.0842, 1.0847, 110}, changed(1.0842, "B", 1.0846, "A", 2)}}},
    {"LowerOfferFromOtherSourceTakesBestOffer",
     {{{"A", 1.0841, 1.0846, 100}, changed(1.0841, "A", 1.0846, "A", 1)},
      {{"B", 1.0840, 1.0845, 110}, changed(1.0841, "A", 1.0845, "B", 2)}}},
    {"BothSidesChangeInOneUpdate",
     {{{"A", 1.0841, 1.0846, 100}, changed(1.0841, "A", 1.0846, "A", 1)},
      {{"B", 1.0842, 1.0845, 110}, changed(1.0842, "B", 1.0845, "B", 2)}}},
    {"WorkedExampleSection8",
     {{{"A", 1.0841, 1.0846, 100}, changed(1.0841, "A", 1.0846, "A", 1)},
      {{"C", 1.0840, 1.0844, 200}, changed(1.0841, "A", 1.0844, "C", 2)},
      {{"B", 1.0842, 1.0845, 300}, changed(1.0842, "B", 1.0844, "C", 3)}}},
    {"NonBestSourceChangeEmitsNothing",
     {{{"A", 1.0841, 1.0846, 100}, changed(1.0841, "A", 1.0846, "A", 1)},
      {{"B", 1.0838, 1.0849, 110}, kUnchanged},
      {{"B", 1.0839, 1.0848, 120}, kUnchanged}}},
    {"SameSourceRequoteSamePricesEmitsNothing",
     {{{"A", 1.0841, 1.0846, 100}, changed(1.0841, "A", 1.0846, "A", 1)},
      {{"A", 1.0841, 1.0846, 200}, kUnchanged}}},
    {"HolderImprovesItsPrice",
     {{{"A", 1.0841, 1.0846, 100}, changed(1.0841, "A", 1.0846, "A", 1)},
      {{"A", 1.0842, 1.0846, 200}, changed(1.0842, "A", 1.0846, "A", 2)}}},
    {"HolderWorsensButStaysBest",
     {{{"A", 1.0842, 1.0845, 100}, changed(1.0842, "A", 1.0845, "A", 1)},
      {{"B", 1.0838, 1.0849, 110}, kUnchanged},
      {{"A", 1.0841, 1.0846, 120}, changed(1.0841, "A", 1.0846, "A", 2)}}},
    // The trigger leaves the best on both sides: the update still carries its timestamps (DD-15).
    {"HolderWorsensFallsBackToNextBest",
     {{{"A", 1.0842, 1.0845, 100}, changed(1.0842, "A", 1.0845, "A", 1)},
      {{"B", 1.0841, 1.0846, 110}, kUnchanged},
      {{"A", 1.0839, 1.0849, 120}, changed(1.0841, "B", 1.0846, "B", 2)}}},

    // FR-6 ties (DD-16): the holder keeps the best; only a strict improvement takes it.
    {"NewcomerAtSamePriceDoesNotTakeBest",
     {{{"B", 1.0841, 1.0846, 100}, changed(1.0841, "B", 1.0846, "B", 1)},
      {{"A", 1.0841, 1.0846, 110}, kUnchanged}}},
    {"HolderRequotesSamePriceKeepsBest",
     {{{"B", 1.0841, 1.0846, 100}, changed(1.0841, "B", 1.0846, "B", 1)},
      {{"A", 1.0841, 1.0846, 110}, kUnchanged},
      {{"B", 1.0841, 1.0846, 120}, kUnchanged}}},
    {"HolderChangesOtherSideKeepsTiedSide",
     {{{"B", 1.0841, 1.0846, 100}, changed(1.0841, "B", 1.0846, "B", 1)},
      {{"A", 1.0841, 1.0847, 110}, kUnchanged},
      {{"B", 1.0841, 1.0845, 120}, changed(1.0841, "B", 1.0845, "B", 2)}}},
    {"StrictImprovementTakesBest",
     {{{"B", 1.0841, 1.0846, 100}, changed(1.0841, "B", 1.0846, "B", 1)},
      {{"A", 1.0841, 1.0846, 110}, kUnchanged},
      {{"A", 1.0842, 1.0845, 120}, changed(1.0842, "A", 1.0845, "A", 2)}}},
    // Holder moves away and the next best price is shared: source changes, price does not.
    {"HolderLeavesSamePriceGoesToOtherSource",
     {{{"A", 1.0842, 1.0845, 100}, changed(1.0842, "A", 1.0845, "A", 1)},
      {{"B", 1.0842, 1.0845, 110}, kUnchanged},
      {{"A", 1.0841, 1.0846, 120}, changed(1.0842, "B", 1.0845, "B", 2)}}},
    {"HolderLeavesTieGoesToFirstSeen",
     {{{"A", 1.0840, 1.0846, 100}, changed(1.0840, "A", 1.0846, "A", 1)},
      {{"B", 1.0840, 1.0846, 110}, kUnchanged},
      {{"C", 1.0841, 1.0845, 120}, changed(1.0841, "C", 1.0845, "C", 2)},
      {{"C", 1.0838, 1.0849, 130}, changed(1.0840, "A", 1.0846, "A", 3)}}},
    // B is seen first but joins 1.0840 after A: on the fallback, first seen wins, not first
    // at the price.
    {"HolderLeavesTieGoesToFirstSeenNotFirstAtPrice",
     {{{"B", 1.0830, 1.0850, 100}, changed(1.0830, "B", 1.0850, "B", 1)},
      {{"A", 1.0840, 1.0849, 110}, changed(1.0840, "A", 1.0849, "A", 2)},
      {{"C", 1.0841, 1.0845, 120}, changed(1.0841, "C", 1.0845, "C", 3)},
      {{"B", 1.0840, 1.0849, 130}, kUnchanged},
      {{"C", 1.0838, 1.0851, 140}, changed(1.0840, "B", 1.0849, "B", 4)}}},

    // V-7: out-of-order per (source, instrument); an equal timestamp replaces.
    // The third step proves the dropped quote was not stored.
    {"OutOfOrderDropped",
     {{{"A", 1.0841, 1.0846, 200}, changed(1.0841, "A", 1.0846, "A", 1)},
      {{"A", 1.0850, 1.0851, 199}, kOutOfOrder},
      {{"A", 1.0841, 1.0846, 200}, kUnchanged}}},
    {"OutOfOrderIsPerSource",
     {{{"A", 1.0841, 1.0846, 200}, changed(1.0841, "A", 1.0846, "A", 1)},
      {{"B", 1.0842, 1.0845, 100}, changed(1.0842, "B", 1.0845, "B", 2)}}},
    {"EqualTimestampLastValueWins",
     {{{"A", 1.0841, 1.0846, 100}, changed(1.0841, "A", 1.0846, "A", 1)},
      {{"A", 1.0842, 1.0846, 100}, changed(1.0842, "A", 1.0846, "A", 2)}}},
    {"EqualTimestampSameValuesEmitsNothing",
     {{{"A", 1.0841, 1.0846, 100}, changed(1.0841, "A", 1.0846, "A", 1)},
      {{"A", 1.0841, 1.0846, 100}, kUnchanged}}},

    // Crossed flag: published as-is and flagged; locked (equal) is not crossed.
    {"LockedSingleSourceNotCrossed",
     {{{"A", 1.0844, 1.0844, 100}, changed(1.0844, "A", 1.0844, "A", 1)}}},
    {"CrossedAcrossSourcesFlagged",
     {{{"A", 1.0845, 1.0846, 100}, changed(1.0845, "A", 1.0846, "A", 1)},
      {{"B", 1.0842, 1.0844, 110}, changed(1.0845, "A", 1.0844, "B", 2, true)}}},
    {"LockedAcrossSourcesNotCrossed",
     {{{"A", 1.0844, 1.0846, 100}, changed(1.0844, "A", 1.0846, "A", 1)},
      {{"B", 1.0842, 1.0844, 110}, changed(1.0844, "A", 1.0844, "B", 2)}}},
    {"UncrossesWhenSourceMoves",
     {{{"A", 1.0845, 1.0846, 100}, changed(1.0845, "A", 1.0846, "A", 1)},
      {{"B", 1.0842, 1.0844, 110}, changed(1.0845, "A", 1.0844, "B", 2, true)},
      {{"A", 1.0843, 1.0846, 120}, changed(1.0843, "A", 1.0844, "B", 3)}}},

    // seq (§5.2, DD-17): starts at 1, moves only when an update is emitted.
    {"SeqIncrementsOnlyOnEmit",
     {{{"A", 1.0841, 1.0846, 100}, changed(1.0841, "A", 1.0846, "A", 1)},
      {{"B", 1.0838, 1.0849, 110}, kUnchanged},
      {{"A", 1.0850, 1.0851, 50}, kOutOfOrder},
      {{"A", 1.0842, 1.0846, 120}, changed(1.0842, "A", 1.0846, "A", 2)},
      {{"B", 1.0839, 1.0848, 130}, kUnchanged},
      {{"B", 1.0843, 1.0845, 140}, changed(1.0843, "B", 1.0845, "B", 3)}}},
};

INSTANTIATE_TEST_SUITE_P(Table, QuoteBookScenario, ::testing::ValuesIn(kCases),
                         [](const ::testing::TestParamInfo<BookCase>& info) {
                           return info.param.name;
                         });

TEST(QuoteBook, CountsSources) {
  QuoteBook book(kInstrument);
  EXPECT_EQ(book.instrument(), kInstrument);
  EXPECT_EQ(book.source_count(), 0U);
  EXPECT_EQ(book.seq(), 0U);
  book.apply(make_quote({"A", 1.0841, 1.0846, 100}));
  book.apply(make_quote({"B", 1.0838, 1.0849, 110}));
  book.apply(make_quote({"A", 1.0842, 1.0846, 120}));
  EXPECT_EQ(book.source_count(), 2U);
}

// FR-8: books are created by their first quote and are independent.
Quote quote_for(const std::string& instrument, const std::string& source, double bid, double offer,
                std::int64_t ts) {
  Quote q = make_quote({source, bid, offer, ts});
  q.instrument = instrument;
  return q;
}

TEST(QuoteBooks, CreatesBookOnFirstQuote) {
  QuoteBooks books;
  EXPECT_EQ(books.size(), 0U);
  EXPECT_EQ(books.find("EURUSD"), nullptr);

  const ApplyResult r = books.apply(quote_for("EURUSD", "A", 1.0841, 1.0846, 100));
  EXPECT_EQ(r.status, ApplyStatus::BestChanged);
  EXPECT_EQ(books.size(), 1U);
  const QuoteBook* book = books.find("EURUSD");
  ASSERT_NE(book, nullptr);
  EXPECT_EQ(book->instrument(), "EURUSD");
  EXPECT_EQ(book->seq(), 1U);
  EXPECT_EQ(books.find("GBPUSD"), nullptr);
}

TEST(QuoteBooks, SeqIsPerInstrument) {
  QuoteBooks books;
  books.apply(quote_for("EURUSD", "A", 1.0841, 1.0846, 100));
  books.apply(quote_for("EURUSD", "A", 1.0842, 1.0846, 110));
  const ApplyResult r = books.apply(quote_for("GBPUSD", "A", 1.2701, 1.2705, 120));
  ASSERT_TRUE(r.update.has_value());
  EXPECT_EQ(r.update.value_or(BestQuoteUpdate{}).seq, 1U);
  EXPECT_EQ(r.update.value_or(BestQuoteUpdate{}).instrument, "GBPUSD");
  EXPECT_EQ(books.size(), 2U);
}

TEST(QuoteBooks, InstrumentsAreIndependent) {
  QuoteBooks books;
  books.apply(quote_for("EURUSD", "A", 1.0841, 1.0846, 200));
  // Same source, older timestamp, other instrument: not out of order (V-7 is per instrument).
  EXPECT_EQ(books.apply(quote_for("GBPUSD", "A", 1.2701, 1.2705, 100)).status,
            ApplyStatus::BestChanged);
  // A better GBPUSD quote leaves EURUSD untouched: re-sending EURUSD's quote changes nothing.
  books.apply(quote_for("GBPUSD", "B", 1.2702, 1.2704, 210));
  EXPECT_EQ(books.apply(quote_for("EURUSD", "A", 1.0841, 1.0846, 220)).status,
            ApplyStatus::BestUnchanged);
  const QuoteBook* eurusd = books.find("EURUSD");
  ASSERT_NE(eurusd, nullptr);
  EXPECT_EQ(eurusd->seq(), 1U);
  EXPECT_EQ(eurusd->source_count(), 1U);
}

TEST(QuoteBooks, OutOfOrderIsReportedAndCreatesNothing) {
  QuoteBooks books;
  books.apply(quote_for("EURUSD", "A", 1.0841, 1.0846, 200));
  EXPECT_EQ(books.apply(quote_for("EURUSD", "A", 1.0842, 1.0846, 100)).status,
            ApplyStatus::OutOfOrder);
  EXPECT_EQ(books.size(), 1U);
}

} // namespace
} // namespace mda
