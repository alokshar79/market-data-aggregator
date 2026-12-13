#include "mda/core/validation.hpp"

#include <cstdint>
#include <limits>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

namespace mda {
namespace {

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr std::string_view kExpectedSource = "SRC_A";

Quote valid_quote() {
  Quote q;
  q.source = std::string(kExpectedSource);
  q.instrument = "EURUSD";
  q.bid = 1.08412;
  q.offer = 1.08419;
  q.ts_ns = 1796993406428000000;
  return q;
}

struct ValidationCase {
  std::string name;
  std::string source;
  std::string instrument;
  double bid;
  double offer;
  std::int64_t ts_ns;
  RejectReason expected;
};

std::ostream& operator<<(std::ostream& os, const ValidationCase& c) {
  return os << c.name;
}

class ValidateTest : public ::testing::TestWithParam<ValidationCase> {};

TEST_P(ValidateTest, ReportsFirstBrokenRule) {
  const ValidationCase& c = GetParam();
  Quote q;
  q.source = c.source;
  q.instrument = c.instrument;
  q.bid = c.bid;
  q.offer = c.offer;
  q.ts_ns = c.ts_ns;
  EXPECT_EQ(validate(q, kExpectedSource), c.expected)
      << "got " << to_string(validate(q, kExpectedSource));
}

const std::string kId32(kMaxIdLength, 'A');
const std::string kId33(kMaxIdLength + 1, 'A');
const double kOneUlpAbove = 1.0 + std::numeric_limits<double>::epsilon();
const std::int64_t kTs = 1796993406428000000;

// Each row changes one thing from a valid quote, except the precedence rows at the end.
const std::vector<ValidationCase> kCases = {
    {"Valid", "SRC_A", "EURUSD", 1.08412, 1.08419, kTs, RejectReason::None},
    // V-2 ids.
    {"EmptySource", "", "EURUSD", 1.1, 1.2, kTs, RejectReason::Ids},
    {"EmptyInstrument", "SRC_A", "", 1.1, 1.2, kTs, RejectReason::Ids},
    {"InstrumentAtMaxLength", "SRC_A", kId32, 1.1, 1.2, kTs, RejectReason::None},
    {"InstrumentOverMaxLength", "SRC_A", kId33, 1.1, 1.2, kTs, RejectReason::Ids},
    {"AllAllowedChars", "SRC_A", "azAZ09._-", 1.1, 1.2, kTs, RejectReason::None},
    {"SpaceInInstrument", "SRC_A", "EUR USD", 1.1, 1.2, kTs, RejectReason::Ids},
    {"SlashInInstrument", "SRC_A", "EUR/USD", 1.1, 1.2, kTs, RejectReason::Ids},
    {"CommaInInstrument", "SRC_A", "EUR,USD", 1.1, 1.2, kTs, RejectReason::Ids},
    {"NonAsciiInInstrument", "SRC_A", "EUR\xC3\xA9", 1.1, 1.2, kTs, RejectReason::Ids},
    {"CarriageReturnInInstrument", "SRC_A", "EURUSD\r", 1.1, 1.2, kTs, RejectReason::Ids},
    {"BadCharInSource", "SRC A", "EURUSD", 1.1, 1.2, kTs, RejectReason::Ids},
    // V-3 source match.
    {"OtherSource", "SRC_B", "EURUSD", 1.1, 1.2, kTs, RejectReason::SourceMismatch},
    {"SourceDiffersInCase", "src_a", "EURUSD", 1.1, 1.2, kTs, RejectReason::SourceMismatch},
    {"SourcePrefixOfExpected", "SRC", "EURUSD", 1.1, 1.2, kTs, RejectReason::SourceMismatch},
    // V-4 prices.
    {"NanBid", "SRC_A", "EURUSD", kNaN, 1.2, kTs, RejectReason::Prices},
    {"NanOffer", "SRC_A", "EURUSD", 1.1, kNaN, kTs, RejectReason::Prices},
    {"InfBid", "SRC_A", "EURUSD", kInf, kInf, kTs, RejectReason::Prices},
    {"InfOffer", "SRC_A", "EURUSD", 1.1, kInf, kTs, RejectReason::Prices},
    {"NegativeInfBid", "SRC_A", "EURUSD", -kInf, 1.2, kTs, RejectReason::Prices},
    {"ZeroBid", "SRC_A", "EURUSD", 0.0, 1.2, kTs, RejectReason::Prices},
    {"NegativeZeroBid", "SRC_A", "EURUSD", -0.0, 1.2, kTs, RejectReason::Prices},
    {"NegativeBid", "SRC_A", "EURUSD", -1.1, 1.2, kTs, RejectReason::Prices},
    {"ZeroOffer", "SRC_A", "EURUSD", 1.1, 0.0, kTs, RejectReason::Prices},
    {"NegativeOffer", "SRC_A", "EURUSD", 1.1, -1.2, kTs, RejectReason::Prices},
    {"SubnormalPrices", "SRC_A", "EURUSD", std::numeric_limits<double>::denorm_min(),
     std::numeric_limits<double>::denorm_min(), kTs, RejectReason::None},
    // V-5 crossed.
    {"Crossed", "SRC_A", "EURUSD", 1.2, 1.1, kTs, RejectReason::Crossed},
    {"CrossedByOneUlp", "SRC_A", "EURUSD", kOneUlpAbove, 1.0, kTs, RejectReason::Crossed},
    {"Locked", "SRC_A", "EURUSD", 1.1, 1.1, kTs, RejectReason::None},
    // V-6 timestamp.
    {"ZeroTimestamp", "SRC_A", "EURUSD", 1.1, 1.2, 0, RejectReason::Timestamp},
    {"NegativeTimestamp", "SRC_A", "EURUSD", 1.1, 1.2, -1, RejectReason::Timestamp},
    {"MinTimestamp", "SRC_A", "EURUSD", 1.1, 1.2, std::numeric_limits<std::int64_t>::min(),
     RejectReason::Timestamp},
    {"TimestampOne", "SRC_A", "EURUSD", 1.1, 1.2, 1, RejectReason::None},
    // Precedence: the first broken rule in the order V-2, V-3, V-4, V-5, V-6 is reported.
    {"IdsBeforeSource", "", "EURUSD", 1.1, 1.2, kTs, RejectReason::Ids},
    {"SourceBeforePrices", "SRC_B", "EURUSD", kNaN, 1.2, kTs, RejectReason::SourceMismatch},
    {"PricesBeforeCrossed", "SRC_A", "EURUSD", kInf, 1.2, kTs, RejectReason::Prices},
    {"NanBidWithHigherOffer", "SRC_A", "EURUSD", kNaN, 0.5, kTs, RejectReason::Prices},
    {"CrossedBeforeTimestamp", "SRC_A", "EURUSD", 1.2, 1.1, 0, RejectReason::Crossed},
};

INSTANTIATE_TEST_SUITE_P(Table, ValidateTest, ::testing::ValuesIn(kCases),
                         [](const auto& info) { return info.param.name; });

TEST(Validate, IgnoresRecvTimestamp) {
  Quote q = valid_quote();
  q.recv_ns = -1;
  EXPECT_EQ(validate(q, kExpectedSource), RejectReason::None);
}

TEST(RejectReasonToString, EveryValueHasADistinctName) {
  const std::vector<std::pair<RejectReason, std::string>> names = {
      {RejectReason::None, "none"},
      {RejectReason::Format, "format"},
      {RejectReason::Ids, "ids"},
      {RejectReason::SourceMismatch, "source_mismatch"},
      {RejectReason::Prices, "prices"},
      {RejectReason::Crossed, "crossed"},
      {RejectReason::Timestamp, "timestamp"},
  };
  for (const auto& [reason, name] : names) {
    EXPECT_EQ(to_string(reason), name);
  }
}

} // namespace
} // namespace mda
