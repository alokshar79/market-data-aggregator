#include "mda/core/parser.hpp"
#include "mda/core/stats.hpp"
#include "mda/core/validation.hpp"
#include "mda/sim/quote_generator.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ostream>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace mda {
namespace {

const std::vector<std::string> kInstruments{"EURUSD", "GBPUSD", "USDJPY"};
constexpr std::int64_t kBaseTs = 1'796'993'406'428'000'000;

QuoteGenerator make(double ratio, std::uint64_t seed) {
  return {"SRC_A", kInstruments, ratio, seed};
}

std::vector<GeneratedLine> generate(QuoteGenerator& gen, std::size_t n) {
  std::vector<GeneratedLine> lines;
  lines.reserve(n);
  for (std::size_t i = 0; i < n; ++i) {
    lines.push_back(gen.next(kBaseTs + static_cast<std::int64_t>(i)));
  }
  return lines;
}

/// What the real parser and validator say about a line (the handler's path).
RejectReason judge(const std::string& text, const std::string& source) {
  const std::optional<Quote> q = parse_quote_line(text);
  return q ? validate(*q, source) : RejectReason::Format;
}

TEST(QuoteGeneratorTest, SameSeedSameLines) {
  QuoteGenerator a = make(0.2, 7);
  QuoteGenerator b = make(0.2, 7);
  const auto la = generate(a, 2000);
  const auto lb = generate(b, 2000);
  for (std::size_t i = 0; i < la.size(); ++i) {
    ASSERT_EQ(la[i].text, lb[i].text) << "line " << i;
    ASSERT_EQ(la[i].expected, lb[i].expected) << "line " << i;
  }
}

TEST(QuoteGeneratorTest, DifferentSeedsDifferentStreams) {
  QuoteGenerator a = make(0.0, 1);
  QuoteGenerator b = make(0.0, 2);
  const auto la = generate(a, 200);
  const auto lb = generate(b, 200);
  std::size_t same = 0;
  for (std::size_t i = 0; i < la.size(); ++i) {
    same += la[i].text == lb[i].text ? 1 : 0;
  }
  // Each instrument has only about 200 bids on the 6-decimal grid (base ± 0.01%), so a line can
  // repeat by chance (about 0.3 expected here). Different streams share almost no lines (DD-29).
  EXPECT_LE(same, 5U);
}

TEST(QuoteGeneratorTest, EveryLineMatchesItsTag) {
  QuoteGenerator gen = make(0.2, 11);
  const auto lines = generate(gen, 100'000);
  std::size_t mismatches = 0;
  for (const GeneratedLine& line : lines) {
    if (judge(line.text, "SRC_A") != line.expected) {
      ADD_FAILURE() << "tag " << to_string(line.expected) << " but judged "
                    << to_string(judge(line.text, "SRC_A")) << ": " << line.text;
      if (++mismatches == 5) {
        break;
      }
    }
  }
}

TEST(QuoteGeneratorTest, EveryInvalidLineOccurs) {
  QuoteGenerator gen = make(1.0, 3);
  std::set<std::string> distinct;
  std::array<std::size_t, kRejectReasonCount> per_reason{};
  for (const GeneratedLine& line : generate(gen, 10'000)) {
    distinct.insert(line.text);
    ++per_reason.at(static_cast<std::size_t>(line.expected));
  }
  EXPECT_EQ(distinct.size(), QuoteGenerator::kInvalidCount);
  EXPECT_EQ(per_reason.at(static_cast<std::size_t>(RejectReason::None)), 0U);
  for (std::size_t r = 1; r < kRejectReasonCount; ++r) {
    EXPECT_GT(per_reason.at(r), 0U) << to_string(static_cast<RejectReason>(r));
  }
}

/// A valid line is uncrossed and within 0.01% of its instrument's base price (§6.4.1).
::testing::AssertionResult plausible(const std::string& text) {
  const std::optional<Quote> q = parse_quote_line(text);
  if (!q) {
    return ::testing::AssertionFailure() << "does not parse: " << text;
  }
  const Quote quote = q.value_or(Quote{});
  const auto k = static_cast<std::size_t>(
      std::find(kInstruments.begin(), kInstruments.end(), quote.instrument) - kInstruments.begin());
  const double base = QuoteGenerator::base_price(k);
  // 1e-6 allows for printing with 6 decimals.
  if (quote.bid >= quote.offer || std::abs(quote.bid - base) > (0.0001 * base) + 1e-6) {
    return ::testing::AssertionFailure() << "implausible: " << text;
  }
  return ::testing::AssertionSuccess();
}

TEST(QuoteGeneratorTest, ValidPricesAreBasePlusOrMinusOffset) {
  QuoteGenerator gen = make(0.0, 5);
  for (std::size_t i = 0; i < 100'000; ++i) {
    ASSERT_TRUE(plausible(gen.next(kBaseTs + static_cast<std::int64_t>(i)).text)) << i;
  }
}

/// Over three sources, the highest bid for each instrument stays below its lowest offer, so no
/// combination of their quotes gives a book crossed across sources (DD-29).
TEST(QuoteGeneratorTest, SourcesNeverCrossEachOther) {
  std::vector<double> max_bid(kInstruments.size(), 0.0);
  std::vector<double> min_offer(kInstruments.size(), 1e9);
  const std::array<const char*, 3> sources{"SRC_A", "SRC_B", "SRC_C"};
  for (std::size_t s = 0; s < sources.size(); ++s) {
    QuoteGenerator gen(sources.at(s), kInstruments, 0.0, 11 + s);
    for (const GeneratedLine& line : generate(gen, 100'000)) {
      const Quote quote = parse_quote_line(line.text).value_or(Quote{});
      const auto k = static_cast<std::size_t>(
          std::find(kInstruments.begin(), kInstruments.end(), quote.instrument) -
          kInstruments.begin());
      ASSERT_LT(k, kInstruments.size()) << line.text;
      max_bid.at(k) = std::max(max_bid.at(k), quote.bid);
      min_offer.at(k) = std::min(min_offer.at(k), quote.offer);
    }
  }
  for (std::size_t k = 0; k < kInstruments.size(); ++k) {
    EXPECT_LT(max_bid.at(k), min_offer.at(k)) << kInstruments.at(k);
  }
}

/// A crossing line is still valid on its own (DD-30): every line matches its tag.
TEST(QuoteGeneratorTest, CrossingLinesMatchTheirTags) {
  for (const bool above : {true, false}) {
    QuoteGenerator gen("SRC_A", kInstruments, 0.2, 7, 50, above);
    std::size_t mismatches = 0;
    for (const GeneratedLine& line : generate(gen, 20'000)) {
      mismatches += judge(line.text, "SRC_A") == line.expected ? 0 : 1;
    }
    EXPECT_EQ(mismatches, 0U) << (above ? "above" : "below");
  }
}

/// The lowest crossing bid above the market is over the highest crossing offer below it, and
/// both are on the far side of every normal quote (DD-30).
TEST(QuoteGeneratorTest, CrossingQuotesCrossEveryOtherKind) {
  QuoteGenerator normal("SRC_A", kInstruments, 0.0, 1, 0);
  QuoteGenerator above("SRC_B", kInstruments, 0.0, 2, 100, true);
  QuoteGenerator below("SRC_C", kInstruments, 0.0, 3, 100, false);
  // Instruments differ between the three lines: compare prices relative to their base.
  const auto rel = [](const Quote& q, double price) {
    const auto idx = static_cast<std::size_t>(
        std::find(kInstruments.begin(), kInstruments.end(), q.instrument) - kInstruments.begin());
    return price / QuoteGenerator::base_price(idx);
  };
  for (std::size_t i = 0; i < 100'000; ++i) {
    const std::int64_t ts = kBaseTs + static_cast<std::int64_t>(i);
    const Quote n = parse_quote_line(normal.next(ts).text).value_or(Quote{});
    const Quote a = parse_quote_line(above.next(ts).text).value_or(Quote{});
    const Quote b = parse_quote_line(below.next(ts).text).value_or(Quote{});
    ASSERT_GT(rel(a, a.bid), rel(n, n.offer)) << i;
    ASSERT_LT(rel(b, b.offer), rel(n, n.bid)) << i;
    ASSERT_GT(rel(a, a.bid), rel(b, b.offer)) << i;
  }
}

TEST(QuoteGeneratorTest, CrossedPctAboveHundredThrows) {
  EXPECT_THROW(QuoteGenerator("SRC_A", kInstruments, 0.0, 1, 101), std::invalid_argument);
}

TEST(QuoteGeneratorTest, NonPositiveTimestampThrows) {
  QuoteGenerator gen = make(0.0, 1);
  EXPECT_THROW(gen.next(0), std::invalid_argument);
}

// ---------------------------------------------------------------------------------------------

struct RatioRow {
  const char* name;
  double ratio;
};

std::ostream& operator<<(std::ostream& os, const RatioRow& r) {
  return os << r.name;
}

class InvalidRatioTest : public ::testing::TestWithParam<RatioRow> {};

TEST_P(InvalidRatioTest, WithinTolerance) {
  constexpr std::size_t kLines = 100'000;
  QuoteGenerator gen = make(GetParam().ratio, 42);
  std::size_t invalid = 0;
  for (const GeneratedLine& line : generate(gen, kLines)) {
    invalid += line.expected == RejectReason::None ? 0 : 1;
  }
  // ±0.005 is over 5 standard deviations at ratio 0.1: a bias check, not a chance failure.
  EXPECT_NEAR(static_cast<double>(invalid) / kLines, GetParam().ratio, 0.005);
}

INSTANTIATE_TEST_SUITE_P(Table, InvalidRatioTest,
                         ::testing::Values(RatioRow{"Zero", 0.0}, RatioRow{"OnePercent", 0.01},
                                           RatioRow{"TenPercent", 0.1}, RatioRow{"Half", 0.5},
                                           RatioRow{"All", 1.0}),
                         [](const ::testing::TestParamInfo<RatioRow>& info) {
                           return std::string(info.param.name);
                         });

struct CrossedPctRow {
  const char* name;
  std::uint32_t pct;
  bool above;
};

std::ostream& operator<<(std::ostream& os, const CrossedPctRow& r) {
  return os << r.name;
}

class CrossedPctTest : public ::testing::TestWithParam<CrossedPctRow> {};

/// The share of valid lines quoted away from the market is crossed_pct% (DD-30). A crossing
/// line is more than 0.03% from the base; a normal one is within 0.01%.
TEST_P(CrossedPctTest, WithinTolerance) {
  constexpr std::size_t kLines = 100'000;
  QuoteGenerator gen("SRC_A", kInstruments, 0.0, 42, GetParam().pct, GetParam().above);
  std::size_t crossing = 0;
  for (const GeneratedLine& line : generate(gen, kLines)) {
    const Quote q = parse_quote_line(line.text).value_or(Quote{});
    const auto k = static_cast<std::size_t>(
        std::find(kInstruments.begin(), kInstruments.end(), q.instrument) - kInstruments.begin());
    const double base = QuoteGenerator::base_price(k);
    crossing += std::abs(q.bid - base) > 0.0003 * base ? 1 : 0;
  }
  EXPECT_NEAR(static_cast<double>(crossing) / kLines, GetParam().pct / 100.0, 0.005);
}

INSTANTIATE_TEST_SUITE_P(Table, CrossedPctTest,
                         ::testing::Values(CrossedPctRow{"Zero", 0, true},
                                           CrossedPctRow{"OnePercent", 1, true},
                                           CrossedPctRow{"TenPercentBelow", 10, false},
                                           CrossedPctRow{"Half", 50, true},
                                           CrossedPctRow{"AllBelow", 100, false}),
                         [](const ::testing::TestParamInfo<CrossedPctRow>& info) {
                           return std::string(info.param.name);
                         });

struct BadConfigRow {
  const char* name;
  std::string source;
  std::vector<std::string> instruments;
  double ratio;
};

std::ostream& operator<<(std::ostream& os, const BadConfigRow& r) {
  return os << r.name;
}

class QuoteGeneratorConstructorTest : public ::testing::TestWithParam<BadConfigRow> {};

TEST_P(QuoteGeneratorConstructorTest, Rejects) {
  const BadConfigRow& row = GetParam();
  EXPECT_THROW(QuoteGenerator(row.source, row.instruments, row.ratio, 1), std::invalid_argument);
}

INSTANTIATE_TEST_SUITE_P(
    Table, QuoteGeneratorConstructorTest,
    ::testing::Values(BadConfigRow{"NoInstruments", "SRC_A", {}, 0.0},
                      BadConfigRow{"RatioBelowZero", "SRC_A", {"EURUSD"}, -0.1},
                      BadConfigRow{"RatioAboveOne", "SRC_A", {"EURUSD"}, 1.1},
                      BadConfigRow{"RatioNan", "SRC_A", {"EURUSD"}, std::nan("")},
                      BadConfigRow{"BadSourceId", "SRC A", {"EURUSD"}, 0.0},
                      BadConfigRow{"EmptySourceId", "", {"EURUSD"}, 0.0},
                      BadConfigRow{"BadInstrumentId", "SRC_A", {"EURUSD", "GBP/USD"}, 0.0},
                      BadConfigRow{"SpoofSourceIdReserved", "SPOOF", {"EURUSD"}, 0.0}),
    [](const ::testing::TestParamInfo<BadConfigRow>& info) {
      return std::string(info.param.name);
    });

} // namespace
} // namespace mda
