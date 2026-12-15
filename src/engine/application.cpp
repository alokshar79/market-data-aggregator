#include "mda/engine/application.hpp"

#include <cstddef>
#include <stdexcept>
#include <utility>

namespace mda {

Application::Application(const AppConfig& config)
    : ingest_(config.ingest_capacity)
    , publish_(config.publish_capacity)
    , publisher_(publish_, stats_, config.port)
    , aggregator_(ingest_, publish_, stats_) {
  if (!config.book_log.empty()) {
    book_log_.open(config.book_log, std::ios::out | std::ios::trunc);
    if (!book_log_) {
      throw std::runtime_error("cannot open the book log: " + config.book_log);
    }
    aggregator_.set_book_log(book_log_);
  }
  feeds_.reserve(config.sources.size());
  for (std::size_t i = 0; i < config.sources.size(); ++i) {
    FeedConfig feed;
    feed.source_id = config.sources[i];
    feed.instruments = config.instruments;
    feed.invalid_ratio = config.invalid_ratio;
    feed.crossed_pct = config.crossed_pct;
    feed.cross_above = i % 2 == 0; // DD-30: alternate, so crossing sources also cross each other.
    feed.seed = config.seed + i;   // §10: source i gets seed + i.
    feed.max_lines = config.max_lines;
    feed.lines_per_second = config.rate;
    feeds_.push_back(std::make_unique<FeedHandler>(std::move(feed), ingest_, stats_));
  }
}

Application::~Application() {
  stop();
}

void Application::start() {
  publisher_.start();
  aggregator_.start();
  for (auto& feed : feeds_) {
    feed->start();
  }
}

void Application::stop() {
  // Signal every handler before joining any, so they wind down in parallel (DD-22 Q2).
  for (auto& feed : feeds_) {
    feed->request_stop();
  }
  for (auto& feed : feeds_) {
    feed->stop(); // Join. Nothing pushes into the ingest queue after this loop.
  }
  aggregator_.stop(); // Closes ingest, applies what is left, flushes pending, closes the ring.
  publisher_.stop();  // The ring is closed: sends everything left, then closes the clients.
  book_log_.flush();  // The aggregator has been joined: every line is written.
}

bool Application::feeds_done() const noexcept {
  for (const auto& feed : feeds_) {
    if (feed->state() != FeedState::kFinished) {
      return false;
    }
  }
  return true;
}

} // namespace mda
