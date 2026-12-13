#include "mda/core/parser.hpp"

#include <array>
#include <charconv>
#include <string>
#include <system_error>

namespace mda {
namespace detail {
namespace {

/// Runs std::from_chars over the whole field and rejects partial parses.
template <typename T> std::optional<T> parse_whole(std::string_view field) noexcept {
  T value{};
  const char* const end = field.data() + field.size();
  // from_chars takes an explicit end pointer, so field.data() need not be null-terminated.
  // NOLINTNEXTLINE(bugprone-suspicious-stringview-data-usage)
  const auto [ptr, ec] = std::from_chars(field.data(), end, value);
  if (ec != std::errc{} || ptr != end) {
    return std::nullopt;
  }
  return value;
}

} // namespace

std::optional<std::int64_t> parse_int64(std::string_view field) noexcept {
  return parse_whole<std::int64_t>(field);
}

std::optional<double> parse_double(std::string_view field) noexcept {
  return parse_whole<double>(field);
}

} // namespace detail

namespace {
constexpr std::size_t kFieldCount = 5;
} // namespace

std::optional<Quote> parse_quote_line(std::string_view line) {
  if (line.size() > kMaxLineLength) {
    return std::nullopt;
  }

  std::array<std::string_view, kFieldCount> fields{};
  std::size_t count = 0;
  std::size_t start = 0;
  while (true) {
    const std::size_t comma = line.find(',', start);
    if (count == fields.size()) {
      return std::nullopt; // more than five fields
    }
    if (comma == std::string_view::npos) {
      fields.at(count++) = line.substr(start);
      break;
    }
    fields.at(count++) = line.substr(start, comma - start);
    start = comma + 1;
  }
  if (count != fields.size()) {
    return std::nullopt;
  }

  const auto bid = detail::parse_double(fields[2]);
  const auto offer = detail::parse_double(fields[3]);
  const auto ts_ns = detail::parse_int64(fields[4]);
  if (!bid || !offer || !ts_ns) {
    return std::nullopt;
  }

  Quote quote;
  quote.source = std::string(fields[0]);
  quote.instrument = std::string(fields[1]);
  quote.bid = *bid;
  quote.offer = *offer;
  quote.ts_ns = *ts_ns;
  return quote;
}

} // namespace mda
