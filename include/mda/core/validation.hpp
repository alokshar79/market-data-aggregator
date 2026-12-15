#pragma once

#include "mda/core/quote.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace mda {

/// Why a feed update was rejected. Each value maps to one stateless rule (requirements §2.2).
enum class RejectReason : std::uint8_t {
  None,           ///< Valid.
  Format,         ///< V-1: wrong field count or unparsable number (reported by the parser).
  Ids,            ///< V-2: empty, too long, or bad characters in an id.
  SourceMismatch, ///< V-3: source id differs from the connection's configured source.
  Prices,         ///< V-4: bid or offer is NaN, infinite or <= 0.
  Crossed,        ///< V-5: bid > offer (bid == offer is accepted).
  Timestamp,      ///< V-6: timestamp <= 0.
};

/// Short stable name for a reason, e.g. "ids". Used in stats output.
std::string_view to_string(RejectReason reason) noexcept;

/// Longest accepted source or instrument id (V-2).
inline constexpr std::size_t kMaxIdLength = 32;

/// V-2: an id is 1 to kMaxIdLength characters from [A-Za-z0-9._-]. Used by validate() for the
/// feed and by parse_command() for client commands (requirements §6.5.1, Q3).
bool is_valid_id(std::string_view id) noexcept;

/// Applies V-2 to V-6 in that order and returns the first rule broken, or RejectReason::None.
/// `expected_source` is the source id configured for the connection the quote arrived on (V-3).
RejectReason validate(const Quote& quote, std::string_view expected_source) noexcept;

} // namespace mda
