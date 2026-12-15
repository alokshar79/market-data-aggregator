#pragma once

#include "mda/core/quote.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace mda {

/// One client command of the publisher protocol (requirements §5.2, §6.5.1).
struct Command {
  enum class Kind : std::uint8_t {
    kSnapshot,  ///< "SNAPSHOT <instrument>"
    kSubscribe, ///< "SUBSCRIBE <instrument>"
    kEmpty,     ///< An empty line: ignored (Q2).
    kBad,       ///< Anything else: answered with "ERR bad command".
  };
  Kind kind = Kind::kBad;
  std::string instrument; ///< Set for kSnapshot and kSubscribe.
};

/// Parses one command line without its '\n'. A single trailing '\r' is ignored (nc, telnet).
/// The verb is upper case, followed by exactly one space and an id that passes V-2 (Q3).
Command parse_command(std::string_view line);

/// "BBO,<seq>,<instrument>,<bid>,<bid_src>,<offer>,<offer_src>,<crossed 0|1>,<ts_ns>\n" (§5.2).
/// Prices use std::to_chars: the shortest text that reads back as the same double, and
/// independent of the locale, like the parser.
std::string format_bbo(const BestQuoteUpdate& update);

} // namespace mda
