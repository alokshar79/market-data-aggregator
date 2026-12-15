#include "mda/core/book_log.hpp"
#include "mda/core/quote_book.hpp"

#include <cstdint>
#include <ostream>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace mda {
namespace {

struct In {
  std::string source;
  double bid;
  double offer;
  std::int64_t ts;
};

struct BookLogCase {
  std::string name;
  std::vector<In> quotes; ///< Applied in order; the line is formatted after the last one.
  std::string expected;
};

std::ostream& operator<<(std::ostream& os, const BookLogCase& c) {
  return os << c.name;
}

class FormatBook : public ::testing::TestWithParam<BookLogCase> {};

TEST_P(FormatBook, ListsEverySourceAndTheBest) {
  QuoteBook book("EURUSD");
  ApplyStatus last = ApplyStatus::BestUnchanged;
  for (const In& in : GetParam().quotes) {
    Quote q;
    q.source = in.source;
    q.instrument = "EURUSD";
    q.bid = in.bid;
    q.offer = in.offer;
    q.ts_ns = in.ts;
    last = book.apply(q).status;
  }
  EXPECT_EQ(format_book(book, last, GetParam().quotes.back().source), GetParam().expected);
}

const std::vector<BookLogCase> kCases = {
    {"FirstQuote",
     {{"A", 1.5, 1.75, 1}},
     "seq=1 EURUSD changed by A | A 1.5/1.75 | best bid 1.5 A, best ask 1.75 A\n"},
    {"BestFromTwoSources",
     {{"A", 1.5, 1.75, 1}, {"B", 1.25, 1.625, 1}},
     "seq=2 EURUSD changed by B | A 1.5/1.75 | B 1.25/1.625 | best bid 1.5 A, best ask 1.625 B\n"},
    {"Unchanged",
     {{"A", 1.5, 1.625, 1}, {"B", 1.25, 1.75, 1}},
     "seq=1 EURUSD unchanged by B | A 1.5/1.625 | B 1.25/1.75 | best bid 1.5 A, best ask 1.625 "
     "A\n"},
    {"OutOfOrderKeepsTheStoredQuote",
     {{"A", 1.5, 1.75, 5}, {"A", 1.25, 2.0, 4}},
     "seq=1 EURUSD out_of_order by A | A 1.5/1.75 | best bid 1.5 A, best ask 1.75 A\n"},
    {"CrossedAcrossSources",
     {{"A", 1.5, 1.75, 1}, {"B", 1.0, 1.25, 1}},
     "seq=2 EURUSD changed by B | A 1.5/1.75 | B 1/1.25 | best bid 1.5 A, best ask 1.25 B, "
     "crossed\n"},
    {"ExactPrices",
     {{"A", 1.08412, 1.08419, 1}},
     "seq=1 EURUSD changed by A | A 1.08412/1.08419 | best bid 1.08412 A, best ask 1.08419 A\n"},
};

INSTANTIATE_TEST_SUITE_P(Table, FormatBook, ::testing::ValuesIn(kCases),
                         [](const auto& info) { return info.param.name; });

} // namespace
} // namespace mda
