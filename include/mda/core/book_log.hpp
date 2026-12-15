#pragma once

#include "mda/core/quote_book.hpp"

#include <string>
#include <string_view>

namespace mda {

/// One line of the book log (requirements §6.7, DD-25): every source's bid/ask in the book, the
/// best bid and ask, and what the quote from `source` did. Pure: the caller writes it. E.g.
///
///   seq=41 EURUSD changed by SRC_B | SRC_A 0.9996/1.0005 | SRC_B 1.0004/1.0008 | best bid
///   1.0004 SRC_B, best ask 1.0005 SRC_A
///
/// on one line, ending in '\n', with ", crossed" appended when the best bid is above the best ask.
/// Prices use the shortest exact form, as in BBO lines (§5.2).
std::string format_book(const QuoteBook& book, ApplyStatus status, std::string_view source);

} // namespace mda
