#pragma once

#include "mda/core/quote.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace mda {

/// Longest accepted feed line, excluding the terminating '\n' (requirements §5.1).
inline constexpr std::size_t kMaxLineLength = 256;

/// Parses one feed line `<source>,<instrument>,<bid>,<offer>,<timestamp_ns>` without its '\n'.
///
/// Checks rule V-1 only: exactly five fields, and every number consumes its whole field.
/// Ids are copied unchecked, and values such as `nan` or `-1` parse, so that validate()
/// can count them under the rule they break. `recv_ns` is left at 0.
/// Returns std::nullopt when the line breaks V-1.
std::optional<Quote> parse_quote_line(std::string_view line);

namespace detail {

/// Parses a whole field as a signed 64-bit integer with std::from_chars
/// (no '+' sign, no whitespace, no trailing characters).
std::optional<std::int64_t> parse_int64(std::string_view field) noexcept;

/// Parses a whole field as a double with std::from_chars (no '+' sign, no whitespace,
/// no hex, no trailing characters). `nan` and `inf` parse; validate() rejects them (V-4).
std::optional<double> parse_double(std::string_view field) noexcept;

} // namespace detail
} // namespace mda
