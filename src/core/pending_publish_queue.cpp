#include "mda/core/pending_publish_queue.hpp"

namespace mda {

bool PendingPublishQueue::push(BestQuoteUpdate update) {
  const auto [it, inserted] = latest_.try_emplace(update.instrument);
  it->second = std::move(update);
  if (inserted) {
    order_.push_back(it->first);
  }
  return !inserted;
}

} // namespace mda
