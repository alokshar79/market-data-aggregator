#pragma once

#include "mda/core/quote.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace mda {

/// What QuoteBook::apply did with a quote.
enum class ApplyStatus : std::uint8_t {
  BestChanged,   ///< Stored. The best bid or offer (price or source) changed: an update is emitted.
  BestUnchanged, ///< Stored. The best bid and offer are unchanged: nothing is emitted (FR-7).
  OutOfOrder,    ///< Dropped: older than the stored quote from the same source (V-7).
};

struct ApplyResult {
  ApplyStatus status = ApplyStatus::BestUnchanged;
  std::optional<BestQuoteUpdate> update; ///< Set only when status == BestChanged.
};

/// Latest quote per source and the best bid/offer for one instrument (FR-5 to FR-7, V-7).
///
/// Single-threaded: owned by the aggregator thread, no locks. Sources are kept in the order they
/// were first seen; the best is recomputed in O(sources) on every stored quote.
///
/// Price ties (FR-6, DD-16): the source holding the best keeps it until another source strictly
/// improves on the price or the holder moves away. If the holder moves away and several sources
/// tie at the new best price, the first source seen for this instrument wins.
class QuoteBook {
public:
  explicit QuoteBook(std::string instrument);

  /// Applies one validated quote for this book's instrument.
  /// An update carries `seq` + 1 (the first is 1, DD-17) and the triggering quote's `ts_ns` and
  /// `recv_ns` (DD-15).
  ApplyResult apply(Quote quote);

  const std::string& instrument() const noexcept { return instrument_; }
  /// Sequence number of the last emitted update; 0 if nothing has been emitted yet.
  std::uint64_t seq() const noexcept { return seq_; }
  std::size_t source_count() const noexcept { return quotes_.size(); }
  /// The latest quote per source, in first-seen order (the book log, DD-25).
  const std::vector<Quote>& quotes() const noexcept { return quotes_; }

  /// The image last emitted (the update the last BestChanged result carried), or std::nullopt
  /// if nothing has been emitted yet. Used to compare what a subscriber saw with the final view
  /// (requirements §6.6, DD-24 Q3).
  std::optional<BestQuoteUpdate> current() const;

private:
  BestQuoteUpdate make_update() const;

  std::string instrument_;
  std::vector<Quote> quotes_; ///< One per source, in first-seen order. Never shrinks.
  std::size_t best_bid_ = 0;  ///< Index into quotes_; meaningful once quotes_ is not empty.
  std::size_t best_offer_ = 0;
  std::uint64_t seq_ = 0;
  std::int64_t last_ts_ns_ = 0; ///< Of the quote that triggered the last update (DD-15).
  std::int64_t last_recv_ns_ = 0;
};

/// All quote books, keyed by instrument. A book is created by the first quote for its instrument
/// (FR-8). Single-threaded, like QuoteBook.
class QuoteBooks {
public:
  /// Routes the quote to its instrument's book, creating the book if needed.
  ApplyResult apply(Quote quote);

  /// The book for `instrument`, or nullptr if no quote for it has been applied.
  const QuoteBook* find(const std::string& instrument) const;
  std::size_t size() const noexcept { return books_.size(); }

private:
  std::unordered_map<std::string, QuoteBook> books_;
};

} // namespace mda
