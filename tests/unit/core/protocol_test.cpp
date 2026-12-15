#include "mda/core/parser.hpp"
#include "mda/core/protocol.hpp"
#include "mda/core/quote.hpp"
#include "mda/core/validation.hpp"

#include <cstdint>
#include <optional>
#include <ostream>
#include <string>
#include <vector>

#include <gtest/gtest.h>

// The publisher protocol as pure functions (requirements §5.2, §6.5.1).

namespace mda {
namespace {

using Kind = Command::Kind;

struct ParseRow {
  std::string name;
  std::string line;
  Kind kind;
  std::string instrument;
};

std::ostream& operator<<(std::ostream& os, const ParseRow& r) {
  return os << r.name;
}

class ParseCommandTest : public ::testing::TestWithParam<ParseRow> {};

TEST_P(ParseCommandTest, ParsesLine) {
  const ParseRow& r = GetParam();
  const Command c = parse_command(r.line);
  EXPECT_EQ(c.kind, r.kind);
  EXPECT_EQ(c.instrument, r.instrument);
}

const std::string kId32(kMaxIdLength, 'A');
const std::string kId33(kMaxIdLength + 1, 'A');

const std::vector<ParseRow> kParseRows = {
    {"Snapshot", "SNAPSHOT EURUSD", Kind::kSnapshot, "EURUSD"},
    {"Subscribe", "SUBSCRIBE EURUSD", Kind::kSubscribe, "EURUSD"},
    {"IdWithAllowedPunctuation", "SUBSCRIBE EUR.USD_1-M", Kind::kSubscribe, "EUR.USD_1-M"},
    {"TrailingCrIgnored", "SNAPSHOT EURUSD\r", Kind::kSnapshot, "EURUSD"},
    {"EmptyLine", "", Kind::kEmpty, ""},
    {"CrOnlyIsEmpty", "\r", Kind::kEmpty, ""},
    {"TwoCrsIsBad", "SNAPSHOT EURUSD\r\r", Kind::kBad, ""},
    {"LowerCaseVerb", "snapshot EURUSD", Kind::kBad, ""},
    {"VerbOnly", "SNAPSHOT", Kind::kBad, ""},
    {"MissingInstrument", "SNAPSHOT ", Kind::kBad, ""},
    {"TwoSpaces", "SNAPSHOT  EURUSD", Kind::kBad, ""},
    {"TrailingSpace", "SNAPSHOT EURUSD ", Kind::kBad, ""},
    {"LeadingSpace", " SNAPSHOT EURUSD", Kind::kBad, ""},
    {"ExtraWord", "SUBSCRIBE EURUSD GBPUSD", Kind::kBad, ""},
    {"TabSeparator", "SNAPSHOT\tEURUSD", Kind::kBad, ""},
    {"UnknownVerb", "HELLO EURUSD", Kind::kBad, ""},
    {"RemovedGetCommand", "GET EURUSD", Kind::kBad, ""},
    {"BadIdCharacter", "SUBSCRIBE EUR/USD", Kind::kBad, ""},
    {"IdAtLimit", "SNAPSHOT " + kId32, Kind::kSnapshot, kId32},
    {"IdTooLong", "SNAPSHOT " + kId33, Kind::kBad, ""},
};

INSTANTIATE_TEST_SUITE_P(Table, ParseCommandTest, ::testing::ValuesIn(kParseRows),
                         [](const auto& info) { return info.param.name; });

BestQuoteUpdate update(std::uint64_t seq, double bid, double offer, bool crossed, std::int64_t ts) {
  BestQuoteUpdate u;
  u.seq = seq;
  u.instrument = "EURUSD";
  u.bid = bid;
  u.bid_src = "SRC_A";
  u.offer = offer;
  u.offer_src = "SRC_B";
  u.crossed = crossed;
  u.ts_ns = ts;
  u.recv_ns = 123; // Not part of the line.
  return u;
}

struct FormatRow {
  std::string name;
  BestQuoteUpdate update;
  std::string expected;
};

std::ostream& operator<<(std::ostream& os, const FormatRow& r) {
  return os << r.name;
}

class FormatBboTest : public ::testing::TestWithParam<FormatRow> {};

TEST_P(FormatBboTest, WritesLine) {
  EXPECT_EQ(format_bbo(GetParam().update), GetParam().expected);
}

const std::vector<FormatRow> kFormatRows = {
    {"Plain", update(7, 1.08412, 1.08419, false, 1796993406428000000),
     "BBO,7,EURUSD,1.08412,SRC_A,1.08419,SRC_B,0,1796993406428000000\n"},
    {"Crossed", update(1, 1.2, 1.1, true, 5), "BBO,1,EURUSD,1.2,SRC_A,1.1,SRC_B,1,5\n"},
    {"WholeNumberPrices", update(2, 100, 101, false, 1), "BBO,2,EURUSD,100,SRC_A,101,SRC_B,0,1\n"},
    {"LargeSeqAndTimestamp", update(18446744073709551615U, 1.5, 1.5, false, 9223372036854775807),
     "BBO,18446744073709551615,EURUSD,1.5,SRC_A,1.5,SRC_B,0,9223372036854775807\n"},
};

INSTANTIATE_TEST_SUITE_P(Table, FormatBboTest, ::testing::ValuesIn(kFormatRows),
                         [](const auto& info) { return info.param.name; });

TEST(FormatBbo, PricesReadBackExactly) {
  // Shortest round-trip text: parsing it back gives the very same double.
  for (const double price : {0.1, 1.0 / 3.0, 1.0842000000000001, 123456.789012345, 5e-324}) {
    const std::string line = format_bbo(update(1, price, price, false, 1));
    const std::string field = line.substr(13, line.find(',', 13) - 13); // After "BBO,1,EURUSD,".
    EXPECT_EQ(detail::parse_double(field).value_or(-1.0), price) << field;
  }
}

} // namespace
} // namespace mda
