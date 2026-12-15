#include "mda/core/validation.hpp"

#include <algorithm>
#include <cmath>

namespace mda {
namespace {

bool id_char(char c) noexcept {
  // Explicit ranges rather than std::isalnum, which depends on the locale.
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' ||
         c == '_' || c == '-';
}

bool valid_price(double price) noexcept {
  // isfinite first: NaN <= 0 is false, so the comparison alone would let NaN through.
  return std::isfinite(price) && price > 0.0;
}

} // namespace

bool is_valid_id(std::string_view id) noexcept {
  if (id.empty() || id.size() > kMaxIdLength) {
    return false;
  }
  return std::all_of(id.begin(), id.end(), id_char);
}

std::string_view to_string(RejectReason reason) noexcept {
  switch (reason) {
  case RejectReason::None:
    return "none";
  case RejectReason::Format:
    return "format";
  case RejectReason::Ids:
    return "ids";
  case RejectReason::SourceMismatch:
    return "source_mismatch";
  case RejectReason::Prices:
    return "prices";
  case RejectReason::Crossed:
    return "crossed";
  case RejectReason::Timestamp:
    return "timestamp";
  }
  return "unknown";
}

RejectReason validate(const Quote& quote, std::string_view expected_source) noexcept {
  if (!is_valid_id(quote.source) || !is_valid_id(quote.instrument)) {
    return RejectReason::Ids;
  }
  if (quote.source != expected_source) {
    return RejectReason::SourceMismatch;
  }
  // V-4 must run before V-5: comparisons with NaN are always false.
  if (!valid_price(quote.bid) || !valid_price(quote.offer)) {
    return RejectReason::Prices;
  }
  if (quote.bid > quote.offer) {
    return RejectReason::Crossed;
  }
  if (quote.ts_ns <= 0) {
    return RejectReason::Timestamp;
  }
  return RejectReason::None;
}

} // namespace mda
