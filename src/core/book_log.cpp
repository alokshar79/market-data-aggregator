#include "mda/core/book_log.hpp"

#include <array>
#include <charconv>
#include <optional>
#include <system_error>

namespace mda {
namespace {

void append_number(std::string& out, double value) {
  std::array<char, 32> buffer{}; // Enough for any double.
  const auto [end, ec] = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
  if (ec == std::errc{}) {
    out.append(buffer.data(), end);
  }
}

std::string_view status_word(ApplyStatus status) noexcept {
  switch (status) {
  case ApplyStatus::BestChanged:
    return "changed";
  case ApplyStatus::BestUnchanged:
    return "unchanged";
  case ApplyStatus::OutOfOrder:
    return "out_of_order";
  }
  return "?";
}

} // namespace

std::string format_book(const QuoteBook& book, ApplyStatus status, std::string_view source) {
  std::string out = "seq=" + std::to_string(book.seq()) + ' ' + book.instrument() + ' ';
  out.append(status_word(status));
  out.append(" by ").append(source);
  for (const Quote& q : book.quotes()) {
    out.append(" | ").append(q.source).append(" ");
    append_number(out, q.bid);
    out += '/';
    append_number(out, q.offer);
  }
  // The best is the image last emitted: a quote that changes nothing leaves it as it was.
  if (const std::optional<BestQuoteUpdate> best = book.current()) {
    out.append(" | best bid ");
    append_number(out, best->bid);
    out.append(" ").append(best->bid_src).append(", best ask ");
    append_number(out, best->offer);
    out.append(" ").append(best->offer_src);
    if (best->crossed) {
      out.append(", crossed");
    }
  }
  out += '\n';
  return out;
}

} // namespace mda
