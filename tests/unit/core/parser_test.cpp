#include "mda/core/parser.hpp"

#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

namespace mda {
namespace {

// ---------------------------------------------------------------------------
// Line parser: field count, field values and V-1 rejections.
// ---------------------------------------------------------------------------

struct LineCase {
  std::string name;
  std::string line;
  bool accepted;
};

std::ostream& operator<<(std::ostream& os, const LineCase& c) {
  return os << c.name;
}

class ParseLineTest : public ::testing::TestWithParam<LineCase> {};

TEST_P(ParseLineTest, AcceptsOrRejects) {
  const LineCase& c = GetParam();
  EXPECT_EQ(parse_quote_line(c.line).has_value(), c.accepted) << "line: \"" << c.line << '"';
}

std::string line_of_length(std::size_t length) {
  // A valid line padded with leading zeros in the timestamp, which from_chars accepts.
  const std::string head = "SRC_A,EURUSD,1.1,1.2,";
  return head + std::string(length - head.size() - 1, '0') + "1";
}

const std::vector<LineCase> kLineCases = {
    // Accepted.
    {"SpecExample", "SRC_A,EURUSD,1.08412,1.08419,1796993406428000000", true},
    {"IntegerPrices", "SRC_A,EURUSD,1,2,1", true},
    {"ExponentPrices", "SRC_A,EURUSD,1.5e-3,2E+1,1", true},
    {"LeadingDotPrice", "SRC_A,EURUSD,.5,1,1", true},
    {"MaxInt64Timestamp", "SRC_A,EURUSD,1,2,9223372036854775807", true},
    {"LineAtMaxLength", line_of_length(kMaxLineLength), true},
    // Values that break later rules still parse, so validate() counts them correctly.
    {"NanPriceParses", "SRC_A,EURUSD,nan,1,1", true},
    {"InfPriceParses", "SRC_A,EURUSD,1,inf,1", true},
    {"NegativePriceParses", "SRC_A,EURUSD,-1,1,1", true},
    {"NegativeTimestampParses", "SRC_A,EURUSD,1,2,-5", true},
    {"EmptyIdsParse", ",,1,2,1", true},
    // V-1: wrong number of fields.
    {"EmptyLine", "", false},
    {"OnlyCommas", ",,,,", false},
    {"FourFields", "SRC_A,EURUSD,1.1,1.2", false},
    {"SixFields", "SRC_A,EURUSD,1.1,1.2,1,X", false},
    {"TrailingComma", "SRC_A,EURUSD,1.1,1.2,1,", false},
    // V-1: bad numbers.
    {"EmptyBid", "SRC_A,EURUSD,,1.2,1", false},
    {"EmptyOffer", "SRC_A,EURUSD,1.1,,1", false},
    {"EmptyTimestamp", "SRC_A,EURUSD,1.1,1.2,", false},
    {"GarbageAfterBid", "SRC_A,EURUSD,1.08x,1.2,1", false},
    {"TrailingSpaceInOffer", "SRC_A,EURUSD,1.1,1.2 ,1", false},
    {"LeadingSpaceInBid", "SRC_A,EURUSD, 1.1,1.2,1", false},
    {"PlusSignBid", "SRC_A,EURUSD,+1.1,1.2,1", false},
    {"HexBid", "SRC_A,EURUSD,0x1p3,9,1", false},
    {"DanglingExponent", "SRC_A,EURUSD,1e,2,1", false},
    {"DecimalTimestamp", "SRC_A,EURUSD,1.1,1.2,1.5", false},
    {"PlusSignTimestamp", "SRC_A,EURUSD,1.1,1.2,+1", false},
    {"TimestampOverflow", "SRC_A,EURUSD,1.1,1.2,9223372036854775808", false},
    {"PriceOverflow", "SRC_A,EURUSD,1e400,1e401,1", false},
    {"PriceUnderflowToZero", "SRC_A,EURUSD,1e-400,1,1", false},
    // V-1: line endings (DD-13: a trailing '\r' is not stripped).
    {"TrailingCarriageReturn", "SRC_A,EURUSD,1.1,1.2,1\r", false},
    {"TrailingNewline", "SRC_A,EURUSD,1.1,1.2,1\n", false},
    // V-1: line length.
    {"LineOverMaxLength", line_of_length(kMaxLineLength + 1), false},
};

INSTANTIATE_TEST_SUITE_P(Table, ParseLineTest, ::testing::ValuesIn(kLineCases),
                         [](const auto& info) { return info.param.name; });

TEST(ParseLine, FillsEveryField) {
  const auto quote = parse_quote_line("SRC_A,EURUSD,1.08412,1.08419,1796993406428000000");
  ASSERT_TRUE(quote.has_value());
  const Quote q = quote.value_or(Quote{});
  EXPECT_EQ(q.source, "SRC_A");
  EXPECT_EQ(q.instrument, "EURUSD");
  EXPECT_DOUBLE_EQ(q.bid, 1.08412);
  EXPECT_DOUBLE_EQ(q.offer, 1.08419);
  EXPECT_EQ(q.ts_ns, 1796993406428000000);
  EXPECT_EQ(q.recv_ns, 0); // stamped later by the feed handler
}

TEST(ParseLine, LineLengthHelperIsExact) {
  EXPECT_EQ(line_of_length(kMaxLineLength).size(), kMaxLineLength);
  EXPECT_EQ(line_of_length(kMaxLineLength + 1).size(), kMaxLineLength + 1);
}

// ---------------------------------------------------------------------------
// Double parser.
// ---------------------------------------------------------------------------

struct DoubleCase {
  std::string name;
  std::string text;
  std::optional<double> expected; // nullopt: rejected. NaN: must parse as NaN.
};

std::ostream& operator<<(std::ostream& os, const DoubleCase& c) {
  return os << c.name;
}

class ParseDoubleTest : public ::testing::TestWithParam<DoubleCase> {};

/// Compares exactly, including the sign of zero; NaN matches NaN.
::testing::AssertionResult same_result(const std::optional<double>& actual,
                                       const std::optional<double>& expected) {
  if (actual.has_value() != expected.has_value()) {
    return ::testing::AssertionFailure() << (actual ? "accepted" : "rejected");
  }
  if (!actual || !expected) {
    return ::testing::AssertionSuccess();
  }
  const double a = actual.value();
  const double e = expected.value();
  const bool same = std::isnan(e) ? std::isnan(a) : (a == e && std::signbit(a) == std::signbit(e));
  if (!same) {
    return ::testing::AssertionFailure() << "parsed " << a << ", expected " << e;
  }
  return ::testing::AssertionSuccess();
}

TEST_P(ParseDoubleTest, ParsesWholeField) {
  const DoubleCase& c = GetParam();
  EXPECT_TRUE(same_result(detail::parse_double(c.text), c.expected)) << "text: \"" << c.text << '"';
}

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
constexpr double kInf = std::numeric_limits<double>::infinity();

const std::vector<DoubleCase> kDoubleCases = {
    {"Plain", "1.08412", 1.08412},
    {"Integer", "2", 2.0},
    {"Exponent", "1.5e-3", 1.5e-3},
    {"TrailingDot", "1.", 1.0},
    {"LeadingDot", ".5", 0.5},
    {"Negative", "-1.25", -1.25},
    {"NegativeZero", "-0", -0.0},
    {"Subnormal", "5e-324", std::numeric_limits<double>::denorm_min()},
    {"Nan", "nan", kNaN},
    {"Inf", "inf", kInf},
    {"NegativeInf", "-inf", -kInf},
    {"Infinity", "infinity", kInf},
    {"Empty", "", std::nullopt},
    {"LeadingSpace", " 1", std::nullopt},
    {"LeadingTab", "\t1", std::nullopt},
    {"PlusSign", "+1", std::nullopt},
    {"Hex", "0x1p3", std::nullopt},
    {"HexUpper", "0X10", std::nullopt},
    {"TrailingGarbage", "1.0abc", std::nullopt},
    {"TrailingSpace", "1.0 ", std::nullopt},
    {"DanglingExponent", "1e", std::nullopt},
    {"Overflow", "1e400", std::nullopt},
    {"UnderflowToZero", "1e-400", std::nullopt},
    {"OnlyDot", ".", std::nullopt},
    {"OnlyMinus", "-", std::nullopt},
};

INSTANTIATE_TEST_SUITE_P(Table, ParseDoubleTest, ::testing::ValuesIn(kDoubleCases),
                         [](const auto& info) { return info.param.name; });

// ---------------------------------------------------------------------------
// Integer parser.
// ---------------------------------------------------------------------------

struct IntCase {
  std::string name;
  std::string text;
  std::optional<std::int64_t> expected;
};

std::ostream& operator<<(std::ostream& os, const IntCase& c) {
  return os << c.name;
}

class ParseInt64Test : public ::testing::TestWithParam<IntCase> {};

TEST_P(ParseInt64Test, ParsesWholeField) {
  const IntCase& c = GetParam();
  EXPECT_EQ(detail::parse_int64(c.text), c.expected) << "text: \"" << c.text << '"';
}

const std::vector<IntCase> kIntCases = {
    {"One", "1", 1},
    {"Zero", "0", 0},
    {"Negative", "-5", -5},
    {"Max", "9223372036854775807", std::numeric_limits<std::int64_t>::max()},
    {"Min", "-9223372036854775808", std::numeric_limits<std::int64_t>::min()},
    {"Empty", "", std::nullopt},
    {"Overflow", "9223372036854775808", std::nullopt},
    {"PlusSign", "+1", std::nullopt},
    {"LeadingSpace", " 1", std::nullopt},
    {"Decimal", "1.5", std::nullopt},
    {"TrailingGarbage", "12a", std::nullopt},
    {"CarriageReturn", "1\r", std::nullopt},
};

INSTANTIATE_TEST_SUITE_P(Table, ParseInt64Test, ::testing::ValuesIn(kIntCases),
                         [](const auto& info) { return info.param.name; });

} // namespace
} // namespace mda
