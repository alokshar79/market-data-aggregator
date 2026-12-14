#pragma once

#include <algorithm>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <vector>

namespace mda {

/// Result of BoundedMpscQueue::pop_batch / pop_batch_for (DD-20, Q1).
enum class PopStatus : std::uint8_t {
  kItems,   ///< At least one item was moved into `out`.
  kTimeout, ///< pop_batch_for only: the timeout passed, the queue is open and empty.
  kClosed,  ///< The queue is closed and fully drained. Every later call returns kClosed too.
};

/// Result of BoundedMpscQueue::push_for (requirements §6.4.2, DD-22 Q1).
enum class PushStatus : std::uint8_t {
  kPushed,  ///< The item was enqueued (and moved from).
  kTimeout, ///< The timeout passed with the queue still full. The item was not moved from.
  kClosed,  ///< The queue is closed. The item was not moved from.
};

/// Bounded multi-producer, single-consumer queue: the ingest queue (requirements §6, §6.2.1).
///
/// - `push` blocks while the queue is full, so backpressure reaches the producers. It never
///   drops an item: it either enqueues it (true) or reports that the queue is closed (false).
///   `push_for` waits at most a timeout, so a producer can check a stop flag while it waits.
/// - `pop_batch` blocks while the queue is empty and moves up to `max` items per wake-up.
///   `pop_batch_for` waits at most a timeout.
/// - `close` wakes every waiting thread. Blocked producers return false (Q3). The consumer
///   drains what is left, then gets kClosed.
///
/// Items from one producer come out in the order that producer pushed them. Exactly one
/// thread may call the pop functions. The queue must outlive every thread that uses it.
template <class T> class BoundedMpscQueue {
public:
  /// Throws std::invalid_argument if `capacity` is 0 (Q9).
  explicit BoundedMpscQueue(std::size_t capacity)
      : capacity_(capacity) {
    if (capacity == 0) {
      throw std::invalid_argument("BoundedMpscQueue: capacity must be at least 1");
    }
  }

  BoundedMpscQueue(const BoundedMpscQueue&) = delete;
  BoundedMpscQueue& operator=(const BoundedMpscQueue&) = delete;
  BoundedMpscQueue(BoundedMpscQueue&&) = delete;
  BoundedMpscQueue& operator=(BoundedMpscQueue&&) = delete;
  ~BoundedMpscQueue() = default;

  /// Enqueues `item`, blocking while the queue is full. Returns false if the queue is (or
  /// becomes, while waiting) closed; `item` is then not moved from.
  bool push(T&& item) { return push_impl(std::move(item), nullptr) == PushStatus::kPushed; }

  /// As push, but waits at most `timeout` for space. Returns kTimeout if the queue is still
  /// full then. `item` is moved from only on kPushed. A zero timeout does not wait.
  PushStatus push_for(T&& item, std::chrono::nanoseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    return push_impl(std::move(item), &deadline);
  }

  /// Clears `out`, then blocks until there is at least one item or the queue is closed, and
  /// moves up to `max` items (max >= 1) into `out`. Never returns kTimeout.
  PopStatus pop_batch(std::vector<T>& out, std::size_t max) {
    out.clear();
    std::unique_lock<std::mutex> lock(mutex_);
    if (items_.empty() && !closed_) {
      consumer_waiting_ = true;
      not_empty_.wait(lock, [this] { return !items_.empty() || closed_; });
      consumer_waiting_ = false;
    }
    return take(lock, out, max);
  }

  /// As pop_batch, but waits at most `timeout`. Returns kTimeout if it passed with the queue
  /// open and empty. A zero timeout does not wait.
  PopStatus pop_batch_for(std::vector<T>& out, std::size_t max, std::chrono::nanoseconds timeout) {
    out.clear();
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::unique_lock<std::mutex> lock(mutex_);
    if (items_.empty() && !closed_) {
      consumer_waiting_ = true;
      not_empty_.wait_until(lock, deadline, [this] { return !items_.empty() || closed_; });
      consumer_waiting_ = false;
    }
    return take(lock, out, max);
  }

  /// Closes the queue. Idempotent. Items already accepted stay poppable (drain after close).
  void close() {
    {
      const std::scoped_lock lock(mutex_);
      closed_ = true;
    }
    not_full_.notify_all();
    not_empty_.notify_all();
  }

  std::size_t capacity() const noexcept { return capacity_; }

  /// Number of producers blocked in push or push_for because the queue is full (Q7). Set under the
  /// mutex just before waiting, so once a caller sees it the producer is inside the wait.
  std::size_t waiting_producers() const {
    const std::scoped_lock lock(mutex_);
    return waiting_producers_;
  }

  /// True while the consumer is blocked in pop_batch or pop_batch_for (Q7).
  bool consumer_waiting() const {
    const std::scoped_lock lock(mutex_);
    return consumer_waiting_;
  }

private:
  /// Shared by push and push_for: waits for space until `deadline` (forever if null).
  PushStatus push_impl(T&& item, const std::chrono::steady_clock::time_point* deadline) {
    {
      std::unique_lock<std::mutex> lock(mutex_);
      if (items_.size() == capacity_ && !closed_) {
        const auto has_space = [this] { return items_.size() < capacity_ || closed_; };
        ++waiting_producers_; // Waiting in push or push_for (Q7).
        if (deadline == nullptr) {
          not_full_.wait(lock, has_space);
        } else {
          not_full_.wait_until(lock, *deadline, has_space);
        }
        --waiting_producers_;
      }
      if (closed_) {
        return PushStatus::kClosed;
      }
      if (items_.size() == capacity_) {
        return PushStatus::kTimeout; // push_for only: the deadline passed while full.
      }
      items_.push_back(std::move(item));
    }
    not_empty_.notify_one(); // Only one consumer can be waiting.
    return PushStatus::kPushed;
  }

  /// Moves up to `max` items into `out`, then unlocks and wakes producers if space was freed.
  PopStatus take(std::unique_lock<std::mutex>& lock, std::vector<T>& out, std::size_t max) {
    assert(max >= 1);
    if (items_.empty()) {
      return closed_ ? PopStatus::kClosed : PopStatus::kTimeout;
    }
    const bool was_full = items_.size() == capacity_;
    const std::size_t n = std::min(max, items_.size());
    for (std::size_t i = 0; i < n; ++i) {
      out.push_back(std::move(items_.front()));
      items_.pop_front();
    }
    lock.unlock();
    if (was_full) {
      not_full_.notify_all(); // n freed slots can unblock up to n producers.
    }
    return PopStatus::kItems;
  }

  mutable std::mutex mutex_;
  std::condition_variable not_empty_; ///< The consumer waits here.
  std::condition_variable not_full_;  ///< Producers wait here.
  std::deque<T> items_;               ///< size() <= capacity_ (Q8).
  const std::size_t capacity_;
  bool closed_ = false;
  std::size_t waiting_producers_ = 0;
  bool consumer_waiting_ = false;
};

} // namespace mda
