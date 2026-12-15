#include "mda/engine/aggregator.hpp"

#include "mda/core/book_log.hpp"

#include <stdexcept>
#include <vector>

namespace mda {

Aggregator::Aggregator(BoundedMpscQueue<Quote>& in, SpscRing<BestQuoteUpdate>& out,
                       Stats& stats) noexcept
    : in_(in)
    , out_(out)
    , core_(stats) {}

void Aggregator::set_book_log(std::ostream& out) {
  if (started_) {
    throw std::logic_error("Aggregator::set_book_log after start");
  }
  core_.set_book_observer(
      [&out](const QuoteBook& book, ApplyStatus status, std::string_view source) {
        out << format_book(book, status, source);
      });
}

Aggregator::~Aggregator() {
  stop();
}

void Aggregator::start() {
  if (started_) {
    throw std::logic_error("Aggregator::start called twice");
  }
  started_ = true;
  thread_ = std::thread([this] { run(); });
}

void Aggregator::stop() {
  if (!thread_.joinable()) {
    return;
  }
  in_.close(); // Idempotent. Every quote already in the queue is still applied.
  thread_.join();
}

void Aggregator::run() {
  const auto push = [this](BestQuoteUpdate& update) { return out_.try_push(update); };
  std::vector<Quote> batch;
  batch.reserve(kMaxBatch);

  for (;;) {
    const PopStatus status = core_.has_pending()
                                 ? in_.pop_batch_for(batch, kMaxBatch, kFlushInterval)
                                 : in_.pop_batch(batch, kMaxBatch);
    if (status == PopStatus::kClosed) {
      break; // Closed and drained: every accepted quote has been applied.
    }
    if (status == PopStatus::kItems) {
      core_.process(batch, push);
    } else {
      core_.flush(push); // Timed out with updates pending (§6.1 rule 3c).
    }
  }

  // Shutdown (§6.1 rule 6): the publisher is still draining the ring, so this ends.
  while (core_.has_pending()) {
    if (core_.flush(push) == 0) {
      std::this_thread::yield();
    }
  }
  out_.close(); // After the last try_push, on this thread (§6.2.2 termination rule).
}

} // namespace mda
