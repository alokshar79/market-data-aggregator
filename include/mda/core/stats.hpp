#pragma once

#include "mda/core/validation.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

namespace mda {

/// One monotonic counter that any thread may update (requirements §6.3.1).
///
/// `fetch_add` is an atomic read-modify-write, so concurrent increments are never lost. Relaxed
/// ordering is enough: no thread reads a counter to decide whether other data is visible, and
/// the final printout runs after every thread is joined (join gives happens-before).
class Counter {
public:
  void add(std::uint64_t n = 1) noexcept { value_.fetch_add(n, std::memory_order_relaxed); }
  std::uint64_t get() const noexcept { return value_.load(std::memory_order_relaxed); }

private:
  std::atomic<std::uint64_t> value_{0};
};

/// Number of RejectReason values, None included (it is unused as an index).
inline constexpr std::size_t kRejectReasonCount =
    static_cast<std::size_t>(RejectReason::Timestamp) + 1;

/// Counters of FR-13 plus three that make the pipeline checkable (DD-21, Q3). Grouped by the
/// thread that writes them, each group on its own cache line, so one writer's updates do not
/// invalidate the line another writer uses (false sharing). Not copyable or movable.
struct Stats {
  /// Written by the feed handlers (M6).
  struct alignas(64) Ingest {
    Counter accepted; ///< Passed V-1 to V-6 and pushed into the ingest queue.
    std::array<Counter, kRejectReasonCount> rejected; ///< Indexed by RejectReason.
  } ingest;

  /// Written by the aggregator thread only.
  struct alignas(64) Aggregation {
    Counter processed;    ///< Quotes popped and applied to the books, out-of-order ones included.
    Counter out_of_order; ///< Dropped by V-7.
    Counter emitted;      ///< BestQuoteUpdates computed (FR-7).
    Counter published;    ///< Accepted by the publish ring.
    Counter conflated;    ///< Replaced a pending update (§6.1 rule 5).
  } aggregation;

  /// Written by the publisher thread only (M7, requirements §6.5.3).
  struct alignas(64) Publication {
    Counter clients;      ///< Client connections accepted.
    Counter slow_clients; ///< Disconnected because a line could not be sent at once (FR-11).
    Counter received;     ///< Updates popped from the publish ring.
  } publication;
};

/// The FR-13 printout: one `name value` line per counter, in pipeline order (DD-24 Q7), e.g.
/// `accepted 1234`, `rejected.ids 3`, `slow_clients 0`. Pure: the caller prints it. The values
/// are final only once every thread that writes them has been joined.
std::string format_stats(const Stats& stats);

} // namespace mda
