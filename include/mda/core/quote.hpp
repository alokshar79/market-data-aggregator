#pragma once

#include <cstdint>
#include <string>

namespace mda {

/// One quote from one source, as carried by the ingest queue (requirements §6).
struct Quote {
  std::string source;
  std::string instrument;
  double bid = 0.0;
  double offer = 0.0;
  std::int64_t ts_ns = 0; ///< Source event time, nanoseconds since the epoch.
  std::int64_t recv_ns =
      0; ///< Stamped by the feed handler on receipt; not part of the wire format.
};

/// A new best bid/offer for one instrument, as carried by the publish queue (requirements §6).
struct BestQuoteUpdate {
  std::uint64_t seq = 0; ///< Per-instrument sequence number (§5.2).
  std::string instrument;
  double bid = 0.0;
  std::string bid_src;
  double offer = 0.0;
  std::string offer_src;
  bool crossed = false; ///< Best bid > best offer across sources (published and flagged).
  /// Event time (source clock) of the quote whose arrival produced this best bid/offer (DD-15).
  /// Not guaranteed to increase within an instrument's stream: sources have different clocks,
  /// so `seq` is the ordering key.
  std::int64_t ts_ns = 0;
  /// When the feed handler received that same triggering quote. Carried end to end so the
  /// publisher can measure latency (§11).
  std::int64_t recv_ns = 0;
};

} // namespace mda
