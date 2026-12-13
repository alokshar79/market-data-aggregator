#pragma once

#include "mda/core/quote.hpp"

#include <cassert>
#include <cstddef>
#include <deque>
#include <string>
#include <unordered_map>
#include <utility>

namespace mda {

/// Updates waiting for space in the publish ring, conflated per instrument (requirements §6.1).
///
/// A FIFO of instruments plus the latest pending update for each:
/// - Order is preserved: nothing is published ahead of what is already pending (rule 1).
/// - Conflation keeps the slot: a newer update for a pending instrument replaces the value in
///   place, so a busy instrument cannot be pushed back over and over (rule 2).
/// - Flushing goes from the front and stops at the first failed push (rule 3).
/// - At most one entry per instrument (rule 4).
///
/// It does not know the ring type. `flush` and `publish` take a callable `try_push` that is
/// called as `bool try_push(BestQuoteUpdate&)`: it returns true if the update was accepted, and
/// it may move from the update only in that case. Single-threaded: owned by the aggregator.
class PendingPublishQueue {
public:
  /// Queues an update. Returns true if it conflated, i.e. replaced a pending update for the
  /// same instrument (the caller counts it in Stats::conflated, rule 5).
  bool push(BestQuoteUpdate update);

  /// Hands pending updates to `try_push`, oldest first, until it refuses one or the queue is
  /// empty. Returns how many were accepted.
  template <class TryPush> std::size_t flush(TryPush try_push);

  /// Publishes one new update without overtaking anything pending: flushes first, then pushes
  /// the update directly if nothing is pending and `try_push` accepts it, otherwise queues it.
  /// Returns true if it conflated (as push()).
  template <class TryPush> bool publish(BestQuoteUpdate update, TryPush try_push);

  bool empty() const noexcept { return order_.empty(); }
  /// Number of pending instruments (at most the number of instruments, rule 4).
  std::size_t size() const noexcept { return order_.size(); }

private:
  std::deque<std::string> order_;                           ///< Instruments, oldest first.
  std::unordered_map<std::string, BestQuoteUpdate> latest_; ///< Pending update per instrument.
};

template <class TryPush> std::size_t PendingPublishQueue::flush(TryPush try_push) {
  std::size_t accepted = 0;
  while (!order_.empty()) {
    const auto it = latest_.find(order_.front());
    assert(it != latest_.end());
    if (!try_push(it->second)) {
      break; // Keep order: nothing behind the front may go first.
    }
    latest_.erase(it);
    order_.pop_front();
    ++accepted;
  }
  return accepted;
}

template <class TryPush>
bool PendingPublishQueue::publish(BestQuoteUpdate update, TryPush try_push) {
  flush(try_push);
  if (order_.empty() && try_push(update)) {
    return false;
  }
  return push(std::move(update));
}

} // namespace mda
