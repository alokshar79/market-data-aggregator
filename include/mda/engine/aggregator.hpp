#pragma once

#include "mda/core/aggregator_core.hpp"
#include "mda/core/quote.hpp"
#include "mda/core/stats.hpp"
#include "mda/queue/bounded_mpsc_queue.hpp"
#include "mda/queue/spsc_ring.hpp"

#include <chrono>
#include <cstddef>
#include <ostream>
#include <thread>

namespace mda {

/// The aggregator thread (requirements §4, §6.3.3): pops quote batches from the ingest queue,
/// runs them through an AggregatorCore and pushes the updates into the publish ring.
///
/// It blocks only on input (NFR-4): `pop_batch` while nothing is pending, `pop_batch_for` with
/// a 1 ms timeout while something is, so the backlog is flushed when no quotes arrive. When
/// the ingest queue is closed and drained, it flushes the pending queue until it is empty and
/// then closes the ring (§6.1 rule 6, §7).
class Aggregator {
public:
  static constexpr std::size_t kMaxBatch = 512;
  static constexpr std::chrono::milliseconds kFlushInterval{1};

  /// The queues and `stats` must outlive the aggregator (§4, Ownership).
  Aggregator(BoundedMpscQueue<Quote>& in, SpscRing<BestQuoteUpdate>& out, Stats& stats) noexcept;
  ~Aggregator(); ///< Calls stop().

  Aggregator(const Aggregator&) = delete;
  Aggregator& operator=(const Aggregator&) = delete;
  Aggregator(Aggregator&&) = delete;
  Aggregator& operator=(Aggregator&&) = delete;

  /// Writes one book-log line per applied quote to `out` from the aggregator thread (DD-25).
  /// Debug only: it is I/O on the thread that must not block (NFR-4), so use it with a rate.
  /// `out` must outlive the aggregator. Throws std::logic_error once the thread has started.
  void set_book_log(std::ostream& out);

  /// Starts the thread. Throws std::logic_error if it was already started.
  void start();

  /// Closes the ingest queue and joins the thread, which first applies every quote still in the
  /// queue and publishes every pending update. Idempotent; does nothing if never started. The
  /// feed handlers must have been joined first (§7), or their later pushes fail.
  void stop();

  /// The books and pending queue. Read only after stop() has returned.
  const AggregatorCore& core() const noexcept { return core_; }

private:
  void run();

  BoundedMpscQueue<Quote>& in_;
  SpscRing<BestQuoteUpdate>& out_;
  AggregatorCore core_;
  bool started_ = false;
  std::thread thread_; ///< Last member: everything the thread uses is built before it.
};

} // namespace mda
