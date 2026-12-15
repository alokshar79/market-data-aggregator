#include "mda/core/cli.hpp"
#include "mda/core/stats.hpp"

#include <functional>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

namespace mda {
namespace {

/// The required options; every row adds its own after these.
const std::vector<std::string> kRequired = {"--sources", "SRC_A,SRC_B", "--instruments",
                                            "EURUSD,GBPUSD"};

std::vector<std::string> with_required(std::vector<std::string> extra) {
  std::vector<std::string> args = kRequired;
  args.insert(args.end(), extra.begin(), extra.end());
  return args;
}

CliResult parse(const std::vector<std::string>& args) {
  const std::vector<std::string_view> views(args.begin(), args.end());
  return parse_args(views);
}

// --- Accepted command lines --------------------------------------------------------------

struct AcceptCase {
  std::string name;
  std::vector<std::string> args;
  std::function<void(AppConfig&)> expect; ///< Changes the defaults into the expected config.
};

std::ostream& operator<<(std::ostream& os, const AcceptCase& c) {
  return os << c.name;
}

AppConfig default_config() {
  AppConfig c;
  c.sources = {"SRC_A", "SRC_B"};
  c.instruments = {"EURUSD", "GBPUSD"};
  return c;
}

::testing::AssertionResult same(const AppConfig& got, const AppConfig& want) {
  if (got.sources != want.sources || got.instruments != want.instruments ||
      got.invalid_ratio != want.invalid_ratio || got.crossed_pct != want.crossed_pct ||
      got.seed != want.seed || got.rate != want.rate || got.port != want.port ||
      got.ingest_capacity != want.ingest_capacity ||
      got.publish_capacity != want.publish_capacity || got.max_lines != want.max_lines ||
      got.book_log != want.book_log) {
    return ::testing::AssertionFailure()
           << "got ratio=" << got.invalid_ratio << " crossed_pct=" << got.crossed_pct
           << " seed=" << got.seed << " rate=" << got.rate << " port=" << got.port
           << " ingest=" << got.ingest_capacity << " publish=" << got.publish_capacity
           << " max_lines=" << got.max_lines << " sources=" << got.sources.size()
           << " instruments=" << got.instruments.size();
  }
  return ::testing::AssertionSuccess();
}

class CliAccepts : public ::testing::TestWithParam<AcceptCase> {};

TEST_P(CliAccepts, ParsesConfig) {
  const AcceptCase& c = GetParam();
  const CliResult r = parse(c.args);
  ASSERT_TRUE(r.config.has_value()) << r.error;
  EXPECT_TRUE(r.error.empty());
  EXPECT_FALSE(r.help);
  AppConfig want = default_config();
  c.expect(want);
  EXPECT_TRUE(same(r.config.value_or(AppConfig{}), want));
}

const std::vector<AcceptCase> kAccepted = {
    {"Minimal", kRequired, [](AppConfig&) {}},
    {"OptionsInAnyOrder",
     {"--instruments", "EURUSD,GBPUSD", "--seed", "7", "--sources", "SRC_A,SRC_B"},
     [](AppConfig& c) { c.seed = 7; }},
    {"OneSourceOneInstrument",
     {"--sources", "A", "--instruments", "X"},
     [](AppConfig& c) {
       c.sources = {"A"};
       c.instruments = {"X"};
     }},
    {"IdCharacters",
     {"--sources", "a.b_c-1", "--instruments", "EUR.USD"},
     [](AppConfig& c) {
       c.sources = {"a.b_c-1"};
       c.instruments = {"EUR.USD"};
     }},
    {"InvalidRatio", with_required({"--invalid-ratio", "0.25"}),
     [](AppConfig& c) { c.invalid_ratio = 0.25; }},
    {"InvalidRatioZero", with_required({"--invalid-ratio", "0"}),
     [](AppConfig& c) { c.invalid_ratio = 0.0; }},
    {"InvalidRatioOne", with_required({"--invalid-ratio", "1"}),
     [](AppConfig& c) { c.invalid_ratio = 1.0; }},
    {"CrossedPctZero", with_required({"--crossed-pct", "0"}),
     [](AppConfig& c) { c.crossed_pct = 0; }},
    {"CrossedPct", with_required({"--crossed-pct", "37"}),
     [](AppConfig& c) { c.crossed_pct = 37; }},
    {"CrossedPctHundred", with_required({"--crossed-pct", "100"}),
     [](AppConfig& c) { c.crossed_pct = 100; }},
    {"Seed", with_required({"--seed", "18446744073709551615"}),
     [](AppConfig& c) { c.seed = 18446744073709551615ULL; }},
    {"Rate", with_required({"--rate", "500"}), [](AppConfig& c) { c.rate = 500; }},
    {"Listen", with_required({"--listen", "65535"}), [](AppConfig& c) { c.port = 65535; }},
    {"ListenZero", with_required({"--listen", "0"}), [](AppConfig& c) { c.port = 0; }},
    {"IngestCapacity", with_required({"--ingest-capacity", "1"}),
     [](AppConfig& c) { c.ingest_capacity = 1; }},
    {"PublishCapacity", with_required({"--publish-capacity", "1"}),
     [](AppConfig& c) { c.publish_capacity = 1; }},
    {"PublishCapacityLarge", with_required({"--publish-capacity", "1048576"}),
     [](AppConfig& c) { c.publish_capacity = 1048576; }},
    {"MaxLines", with_required({"--max-lines", "1000"}), [](AppConfig& c) { c.max_lines = 1000; }},
    {"BookLog", with_required({"--book-log", "/tmp/book.log"}),
     [](AppConfig& c) { c.book_log = "/tmp/book.log"; }},
    {"AllOptions",
     with_required({"--invalid-ratio", "0.5", "--seed", "1", "--rate", "10", "--listen", "9100",
                    "--ingest-capacity", "8", "--publish-capacity", "4", "--max-lines", "3"}),
     [](AppConfig& c) {
       c.invalid_ratio = 0.5;
       c.seed = 1;
       c.rate = 10;
       c.port = 9100;
       c.ingest_capacity = 8;
       c.publish_capacity = 4;
       c.max_lines = 3;
     }},
};

INSTANTIATE_TEST_SUITE_P(Table, CliAccepts, ::testing::ValuesIn(kAccepted),
                         [](const auto& info) { return info.param.name; });

TEST(CliHelp, HelpWinsOverEverythingElse) {
  for (const std::vector<std::string>& args :
       {std::vector<std::string>{"--help"}, std::vector<std::string>{"--bogus", "--help"}}) {
    const CliResult r = parse(args);
    EXPECT_TRUE(r.help);
    EXPECT_FALSE(r.config.has_value());
    EXPECT_TRUE(r.error.empty());
  }
  EXPECT_NE(usage().find("--sources"), std::string::npos);
}

// --- Rejected command lines (FR-15) ------------------------------------------------------

struct RejectCase {
  std::string name;
  std::vector<std::string> args;
  std::string option; ///< The error must start with this option's name.
};

std::ostream& operator<<(std::ostream& os, const RejectCase& c) {
  return os << c.name;
}

class CliRejects : public ::testing::TestWithParam<RejectCase> {};

TEST_P(CliRejects, FailsNamingTheOption) {
  const RejectCase& c = GetParam();
  const CliResult r = parse(c.args);
  EXPECT_FALSE(r.config.has_value());
  EXPECT_FALSE(r.help);
  EXPECT_EQ(r.error.rfind(c.option + ": ", 0), 0U) << "error: " << r.error;
}

const std::vector<RejectCase> kRejected = {
    {"NoArgs", {}, "--sources"},
    {"MissingSources", {"--instruments", "EURUSD"}, "--sources"},
    {"MissingInstruments", {"--sources", "SRC_A"}, "--instruments"},
    {"EmptyList", {"--sources", "", "--instruments", "X"}, "--sources"},
    {"EmptyItem", {"--sources", "A,,B", "--instruments", "X"}, "--sources"},
    {"TrailingComma", {"--sources", "A,", "--instruments", "X"}, "--sources"},
    {"DuplicateSource", {"--sources", "A,B,A", "--instruments", "X"}, "--sources"},
    {"DuplicateInstrument", {"--sources", "A", "--instruments", "X,X"}, "--instruments"},
    {"BadId", {"--sources", "A", "--instruments", "EUR/USD"}, "--instruments"},
    {"IdTooLong", {"--sources", std::string(33, 'A'), "--instruments", "X"}, "--sources"},
    {"UnknownOption", with_required({"--bogus", "1"}), "--bogus"},
    {"StrayWord", with_required({"extra"}), "extra"},
    {"SingleDash", with_required({"-listen", "9000"}), "-listen"},
    {"MissingValue", with_required({"--listen"}), "--listen"},
    {"RepeatedOption", with_required({"--seed", "1", "--seed", "2"}), "--seed"},
    {"RepeatedRequired", with_required({"--sources", "C"}), "--sources"},
    {"PortNotNumber", with_required({"--listen", "http"}), "--listen"},
    {"PortTooBig", with_required({"--listen", "65536"}), "--listen"},
    {"PortNegative", with_required({"--listen", "-1"}), "--listen"},
    {"PortPlusSign", with_required({"--listen", "+9000"}), "--listen"},
    {"PortTrailingGarbage", with_required({"--listen", "9000x"}), "--listen"},
    {"PortEmpty", with_required({"--listen", ""}), "--listen"},
    {"RatioBelowZero", with_required({"--invalid-ratio", "-0.1"}), "--invalid-ratio"},
    {"RatioAboveOne", with_required({"--invalid-ratio", "1.0001"}), "--invalid-ratio"},
    {"RatioNan", with_required({"--invalid-ratio", "nan"}), "--invalid-ratio"},
    {"RatioNotNumber", with_required({"--invalid-ratio", "half"}), "--invalid-ratio"},
    {"CrossedPctAboveHundred", with_required({"--crossed-pct", "101"}), "--crossed-pct"},
    {"CrossedPctNegative", with_required({"--crossed-pct", "-1"}), "--crossed-pct"},
    {"CrossedPctFraction", with_required({"--crossed-pct", "1.5"}), "--crossed-pct"},
    {"CrossedPctNotNumber", with_required({"--crossed-pct", "abc"}), "--crossed-pct"},
    {"CrossedPctEmpty", with_required({"--crossed-pct", ""}), "--crossed-pct"},
    {"SeedNotNumber", with_required({"--seed", "abc"}), "--seed"},
    {"SeedNegative", with_required({"--seed", "-1"}), "--seed"},
    {"SeedTooBig", with_required({"--seed", "18446744073709551616"}), "--seed"},
    {"RateNegative", with_required({"--rate", "-5"}), "--rate"},
    {"RateTooBig", with_required({"--rate", "4294967296"}), "--rate"},
    {"IngestCapacityZero", with_required({"--ingest-capacity", "0"}), "--ingest-capacity"},
    {"PublishCapacityNotPowerOfTwo", with_required({"--publish-capacity", "1000"}),
     "--publish-capacity"},
    {"PublishCapacityZero", with_required({"--publish-capacity", "0"}), "--publish-capacity"},
    {"MaxLinesNotNumber", with_required({"--max-lines", "many"}), "--max-lines"},
    {"BookLogEmpty", with_required({"--book-log", ""}), "--book-log"},
};

INSTANTIATE_TEST_SUITE_P(Table, CliRejects, ::testing::ValuesIn(kRejected),
                         [](const auto& info) { return info.param.name; });

// --- The stats printout (FR-13) ----------------------------------------------------------

TEST(FormatStats, PrintsEveryCounter) {
  Stats stats;
  stats.ingest.accepted.add(100);
  for (std::size_t i = 1; i < kRejectReasonCount; ++i) {
    stats.ingest.rejected.at(i).add(i); // format 1, ids 2, ... timestamp 6
  }
  stats.aggregation.processed.add(99);
  stats.aggregation.out_of_order.add(7);
  stats.aggregation.emitted.add(50);
  stats.aggregation.published.add(40);
  stats.aggregation.conflated.add(10);
  stats.publication.clients.add(3);
  stats.publication.slow_clients.add(1);
  stats.publication.received.add(39);
  EXPECT_EQ(format_stats(stats), "accepted 100\n"
                                 "rejected.format 1\n"
                                 "rejected.ids 2\n"
                                 "rejected.source_mismatch 3\n"
                                 "rejected.prices 4\n"
                                 "rejected.crossed 5\n"
                                 "rejected.timestamp 6\n"
                                 "processed 99\n"
                                 "out_of_order 7\n"
                                 "emitted 50\n"
                                 "published 40\n"
                                 "conflated 10\n"
                                 "clients 3\n"
                                 "slow_clients 1\n"
                                 "received 39\n");
}

} // namespace
} // namespace mda
