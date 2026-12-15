#pragma once

#include "mda/core/quote.hpp"
#include "mda/core/stats.hpp"
#include "mda/queue/bounded_mpsc_queue.hpp"
#include "mda/sim/quote_generator.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

namespace mda {

/// One simulated source (requirements §6.4.3, FR-1).
struct FeedConfig {
  std::string source_id;                ///< Every line must carry this id (V-3).
  std::vector<std::string> instruments; ///< The instruments this source quotes.
  double invalid_ratio = 0.0;           ///< Share of invalid lines, in [0, 1].
  std::uint32_t crossed_pct = 0;        ///< % of valid lines quoted away from the market (DD-30).
  bool cross_above = true;              ///< Away above or below; sources alternate (DD-30).
  std::uint64_t seed = 42;              ///< The application gives source i the seed `seed + i`.
  std::uint64_t max_lines = 0;          ///< Finish after this many lines; 0 = until stopped (Q4).
  /// Lines per second: the thread sleeps 1 s / rate after each line, so the real rate is a
  /// little lower. 0 = as fast as the queue takes them (DD-23: added back so `nc` clients can
  /// keep up). A stop request is seen after the current sleep, so within 1 s / rate.
  std::uint32_t lines_per_second = 0;
  /// Longest wait in a full-queue push before the stop flag is checked again (§4).
  std::chrono::milliseconds poll_interval{100};
};

enum class FeedState : std::uint8_t {
  kIdle,     ///< Not started.
  kRunning,  ///< The thread is generating.
  kFinished, ///< max_lines reached; the thread has ended on its own.
  kStopped,  ///< Ended because stop was requested (or the queue closed).
};

/// The feed-handler thread of one simulated source (requirements §4, §6.4.3).
///
/// It generates feed lines, at a configured rate or as fast as the ingest queue takes them
/// (DD-23), parses
/// them (V-1), validates them against its source id (V-2 to V-6), stamps `recv_ns` and pushes
/// the valid ones. While the queue is full it waits, so a slow aggregator slows every source
/// down (backpressure). Each line is counted in Stats::ingest as accepted or rejected.
class FeedHandler {
public:
  /// Throws std::invalid_argument for a bad config (see QuoteGenerator). `out` and `stats` must
  /// outlive the handler (§4, Ownership).
  FeedHandler(FeedConfig config, BoundedMpscQueue<Quote>& out, Stats& stats);
  ~FeedHandler(); ///< Calls stop().

  FeedHandler(const FeedHandler&) = delete;
  FeedHandler& operator=(const FeedHandler&) = delete;
  FeedHandler(FeedHandler&&) = delete;
  FeedHandler& operator=(FeedHandler&&) = delete;

  /// Starts the thread. Throws std::logic_error if it was already started.
  void start();

  /// Asks the thread to stop and returns at once. The thread sees it within about one
  /// poll_interval, so the application can signal every handler before joining any (Q2).
  void request_stop() noexcept;

  /// request_stop(), then joins the thread. Idempotent; does nothing if never started. A quote
  /// that is still waiting for space in a full queue is dropped: it was never accepted (Q1).
  void stop();

  FeedState state() const noexcept { return state_.load(); }
  std::uint64_t lines_generated() const noexcept { return lines_.load(); }
  const std::string& source_id() const noexcept { return config_.source_id; }

private:
  void run();
  /// Parses, validates, counts and pushes one line. False if stopping while the queue was full.
  bool handle_line(const std::string& text);
  /// Pushes, waiting while the queue is full. False if stopping or the queue closed.
  bool push_until_stopped(Quote&& quote);

  FeedConfig config_;
  QuoteGenerator generator_; ///< Used only by the thread once it has started.
  BoundedMpscQueue<Quote>& out_;
  Stats& stats_;
  std::atomic<bool> stop_{false};
  std::atomic<FeedState> state_{FeedState::kIdle};
  std::atomic<std::uint64_t> lines_{0};
  bool started_ = false;
  std::thread thread_; ///< Last member: everything the thread uses is built before it.
};

} // namespace mda
