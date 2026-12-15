#pragma once

#include "mda/core/cli.hpp"
#include "mda/core/quote.hpp"
#include "mda/core/quote_book.hpp"
#include "mda/core/stats.hpp"
#include "mda/engine/aggregator.hpp"
#include "mda/engine/feed_handler.hpp"
#include "mda/engine/publisher.hpp"
#include "mda/queue/bounded_mpsc_queue.hpp"
#include "mda/queue/spsc_ring.hpp"

#include <cstdint>
#include <fstream>
#include <memory>
#include <vector>

namespace mda {

/// The whole pipeline of one process (requirements §6.6, §4 Ownership): the two queues, Stats,
/// the publisher, the aggregator and one feed handler per source.
///
/// The members are declared in construction order: Stats and the queues first, then the
/// components downstream to upstream. Destruction runs in reverse, feed handlers first, so even
/// when a constructor or start() throws, the threads are stopped in the §7 order.
class Application {
public:
  /// Builds everything and starts no thread. Throws std::system_error if the port cannot be
  /// bound, std::invalid_argument if a generator rejects its configuration (e.g. source
  /// "SPOOF"), std::runtime_error if the book log cannot be opened; all before any thread
  /// exists (FR-15).
  explicit Application(const AppConfig& config);
  ~Application(); ///< Calls stop().

  Application(const Application&) = delete;
  Application& operator=(const Application&) = delete;
  Application(Application&&) = delete;
  Application& operator=(Application&&) = delete;

  /// Starts the threads downstream first: publisher, aggregator, then the feed handlers, so no
  /// update waits for a consumer that is not running. Call at most once.
  void start();

  /// The §7 shutdown: signals every feed handler, joins them, then stops the aggregator (which
  /// drains the ingest queue, flushes and closes the ring) and the publisher (which sends what
  /// is left and closes its clients). Idempotent; safe if start() was never called or threw.
  void stop();

  /// The port the publisher listens on (the real one when configured with port 0).
  std::uint16_t port() const noexcept { return publisher_.port(); }
  /// The counters; final only after stop().
  const Stats& stats() const noexcept { return stats_; }
  /// The final view. Read only after stop().
  const QuoteBooks& books() const noexcept { return aggregator_.core().books(); }
  /// True when every feed handler has made its max_lines lines (tests; never true with 0).
  bool feeds_done() const noexcept;

private:
  Stats stats_;
  std::ofstream book_log_; ///< Open only with --book-log; outlives the aggregator that writes it.
  BoundedMpscQueue<Quote> ingest_;
  SpscRing<BestQuoteUpdate> publish_;
  Publisher publisher_;
  Aggregator aggregator_;
  std::vector<std::unique_ptr<FeedHandler>> feeds_; ///< FeedHandler is not movable.
};

} // namespace mda
