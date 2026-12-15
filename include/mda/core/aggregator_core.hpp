#pragma once

#include "mda/core/pending_publish_queue.hpp"
#include "mda/core/quote.hpp"
#include "mda/core/quote_book.hpp"
#include "mda/core/stats.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mda {

/// The aggregator's logic without a thread (requirements §6.3.2): applies quotes to the books
/// and publishes every resulting update in order, through the pending-publish queue (§6.1).
///
/// It knows no ring type. `process` and `flush` take a callable `try_push`, called as
/// `bool try_push(BestQuoteUpdate&)`, that may move from the update only when it returns true
/// (the PendingPublishQueue contract). Single-threaded: owned by the aggregator thread.
class AggregatorCore {
public:
  /// `stats` must outlive the core.
  explicit AggregatorCore(Stats& stats) noexcept
      : stats_(stats) {}

  /// Called after every applied quote with its instrument's book, what apply() did and the
  /// quote's source: the book log (DD-25). Unset by default, and then it costs one test of an
  /// empty std::function per quote.
  using BookObserver =
      std::function<void(const QuoteBook& book, ApplyStatus status, std::string_view source)>;
  void set_book_observer(BookObserver observer) { observer_ = std::move(observer); }

  // Not copyable or movable: a copy would share `stats` and duplicate pending updates.
  AggregatorCore(const AggregatorCore&) = delete;
  AggregatorCore& operator=(const AggregatorCore&) = delete;
  AggregatorCore(AggregatorCore&&) = delete;
  AggregatorCore& operator=(AggregatorCore&&) = delete;
  ~AggregatorCore() = default;

  /// Applies the quotes in order and publishes every update they produce, never ahead of
  /// anything pending. Flushes the pending queue before and after the batch (§6.1 rule 3).
  /// Moves from the quotes; the caller reuses the vector.
  template <class TryPush> void process(std::vector<Quote>& batch, TryPush try_push);

  /// Hands pending updates to `try_push`, oldest first, until it refuses one or none is left.
  /// Returns how many were accepted.
  template <class TryPush> std::size_t flush(TryPush try_push);

  bool has_pending() const noexcept { return !pending_.empty(); }
  std::size_t pending_size() const noexcept { return pending_.size(); }
  const QuoteBooks& books() const noexcept { return books_; }

private:
  QuoteBooks books_;
  PendingPublishQueue pending_;
  Stats& stats_;
  BookObserver observer_;
};

namespace detail {
/// Adds `n` unless it is zero, so idle batches do not touch the counter's cache line.
inline void add_nonzero(Counter& c, std::uint64_t n) noexcept {
  if (n != 0) {
    c.add(n);
  }
}
} // namespace detail

template <class TryPush> void AggregatorCore::process(std::vector<Quote>& batch, TryPush try_push) {
  std::uint64_t published = 0;
  std::uint64_t out_of_order = 0;
  std::uint64_t emitted = 0;
  std::uint64_t conflated = 0;
  const auto counted = [&](BestQuoteUpdate& update) {
    if (!try_push(update)) {
      return false;
    }
    ++published;
    return true;
  };

  pending_.flush(counted); // Rule 3(a).
  for (Quote& quote : batch) {
    std::string source; // Kept only for the observer: apply() takes the quote.
    std::string instrument;
    if (observer_) {
      source = quote.source;
      instrument = quote.instrument;
    }
    ApplyResult r = books_.apply(std::move(quote)); // V-7 is checked in the book.
    if (observer_) {
      if (const QuoteBook* book = books_.find(instrument); book != nullptr) {
        observer_(*book, r.status, source);
      }
    }
    if (r.status == ApplyStatus::OutOfOrder) {
      ++out_of_order;
    } else if (r.status == ApplyStatus::BestChanged && r.update.has_value()) {
      ++emitted;
      // publish() flushes first and queues behind anything pending (rule 1). It returns true
      // when the update replaced a pending one in place (rules 2 and 5).
      if (pending_.publish(std::move(*r.update), counted)) {
        ++conflated;
      }
    }
  }
  pending_.flush(counted); // Rule 3(b).

  auto& s = stats_.aggregation;
  detail::add_nonzero(s.processed, batch.size());
  detail::add_nonzero(s.out_of_order, out_of_order);
  detail::add_nonzero(s.emitted, emitted);
  detail::add_nonzero(s.published, published);
  detail::add_nonzero(s.conflated, conflated);
}

template <class TryPush> std::size_t AggregatorCore::flush(TryPush try_push) {
  const std::size_t accepted = pending_.flush(std::move(try_push));
  detail::add_nonzero(stats_.aggregation.published, accepted);
  return accepted;
}

} // namespace mda
