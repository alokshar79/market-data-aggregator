#include "mda/engine/feed_handler.hpp"

#include "mda/core/parser.hpp"
#include "mda/core/validation.hpp"

#include <algorithm>
#include <optional>
#include <stdexcept>
#include <utility>

namespace mda {
namespace {

std::int64_t ns_since_epoch(std::chrono::system_clock::time_point t) {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count();
}

std::int64_t steady_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

} // namespace

FeedHandler::FeedHandler(FeedConfig config, BoundedMpscQueue<Quote>& out, Stats& stats)
    : config_(std::move(config))
    , generator_(config_.source_id, config_.instruments, config_.invalid_ratio, config_.seed,
                 config_.crossed_pct, config_.cross_above)
    , out_(out)
    , stats_(stats) {}

FeedHandler::~FeedHandler() {
  stop();
}

void FeedHandler::start() {
  if (started_) {
    throw std::logic_error("FeedHandler::start called twice");
  }
  started_ = true;
  thread_ = std::thread([this] { run(); });
}

void FeedHandler::request_stop() noexcept {
  stop_.store(true);
}

void FeedHandler::stop() {
  request_stop();
  if (thread_.joinable()) {
    thread_.join();
  }
}

bool FeedHandler::push_until_stopped(Quote&& quote) {
  for (;;) {
    // push_for moves from `quote` only when it returns kPushed, so retrying with it is safe.
    // NOLINTNEXTLINE(bugprone-use-after-move)
    switch (out_.push_for(std::move(quote), config_.poll_interval)) {
    case PushStatus::kPushed:
      return true;
    case PushStatus::kClosed:
      // Safety net. In the §7 order main stops and joins every feed handler before the ingest
      // queue is closed, so this is reached only if the queue was closed out of order (e.g.
      // while unwinding after an error). Stop cleanly instead of retrying a closed queue.
      request_stop();
      return false;
    case PushStatus::kTimeout:
      if (stop_.load()) {
        return false; // Never accepted into the queue, so FR-14 does not cover it (Q1).
      }
      break; // Still full: keep waiting (backpressure).
    }
  }
}

bool FeedHandler::handle_line(const std::string& text) {
  std::optional<Quote> parsed = parse_quote_line(text); // V-1
  if (!parsed) {
    stats_.ingest.rejected.at(static_cast<std::size_t>(RejectReason::Format)).add();
    return true;
  }
  Quote quote = std::move(*parsed);
  const RejectReason reason = validate(quote, config_.source_id); // V-2..V-6
  if (reason != RejectReason::None) {
    stats_.ingest.rejected.at(static_cast<std::size_t>(reason)).add();
    return true;
  }
  quote.recv_ns = steady_ns(); // Received and decoded (Q7).
  if (!push_until_stopped(std::move(quote))) {
    return false; // Stopping while the queue is full: this quote is dropped (Q1).
  }
  stats_.ingest.accepted.add();
  return true;
}

void FeedHandler::run() {
  state_.store(FeedState::kRunning);
  std::int64_t last_ts = 0;
  std::uint64_t lines = 0;
  const auto pause =
      config_.lines_per_second == 0
          ? std::chrono::nanoseconds::zero()
          : std::chrono::nanoseconds(std::chrono::seconds(1)) / config_.lines_per_second;
  while (!stop_.load() && (config_.max_lines == 0 || lines < config_.max_lines)) {
    // Strictly increasing per source, even if the system clock steps back.
    last_ts = std::max(ns_since_epoch(std::chrono::system_clock::now()), last_ts + 1);
    const bool keep_going = handle_line(generator_.next(last_ts).text); // Tag: tests only.
    lines_.store(++lines);
    if (!keep_going) {
      break;
    }
    if (pause.count() != 0) {
      std::this_thread::sleep_for(pause); // Rate control only; correctness does not depend on it.
    }
  }
  state_.store(stop_.load() ? FeedState::kStopped : FeedState::kFinished);
}

} // namespace mda
