#pragma once

#include <atomic>
#include <cstddef>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace mda {

/// Bounded lock-free single-producer, single-consumer ring: the publish queue (requirements
/// §6, §6.2.2).
///
/// `head_` and `tail_` are free-running counters; the slot is `index & mask_`. The ring holds
/// `tail - head` items, so every slot is usable. Unsigned arithmetic stays correct when the
/// counters wrap, because the capacity is a power of two.
///
/// Slot hand-over: the producer writes a slot, then publishes it with `tail_.store(release)`;
/// the consumer's `tail_.load(acquire)` then sees the slot. The consumer moves out of a slot,
/// then frees it with `head_.store(release)`; the producer's `head_.load(acquire)` sees that.
/// Each side caches the other side's index and re-reads it only when the cache says full or
/// empty (Q6). The indices live on separate cache lines to avoid false sharing.
///
/// Exactly one thread may call try_push/close and exactly one thread may call try_pop/closed.
/// T must be default-constructible and move-assignable, and not bool: slots are built up front
/// in a std::vector that is never resized (Q5).
template <class T> class SpscRing {
  // std::vector<bool> packs slots into shared bytes, so the two threads would race.
  static_assert(!std::is_same_v<T, bool>, "SpscRing<bool> is not supported");

public:
  /// Throws std::invalid_argument unless `capacity` is a power of two (>= 1) (Q9).
  explicit SpscRing(std::size_t capacity)
      : mask_(capacity - 1)
      , slots_(make_slots(capacity)) {}

  SpscRing(const SpscRing&) = delete;
  SpscRing& operator=(const SpscRing&) = delete;
  SpscRing(SpscRing&&) = delete;
  SpscRing& operator=(SpscRing&&) = delete;
  ~SpscRing() = default;

  /// Producer only. Moves from `item` into the ring and returns true, or returns false if the
  /// ring is full and leaves `item` untouched (the PendingPublishQueue contract, M3).
  bool try_push(T& item) {
    const std::size_t tail = tail_.load(std::memory_order_relaxed); // Only we write tail_.
    if (tail - head_cache_ == capacity()) {
      head_cache_ = head_.load(std::memory_order_acquire);
      if (tail - head_cache_ == capacity()) {
        return false;
      }
    }
    slots_[tail & mask_] = std::move(item);
    tail_.store(tail + 1, std::memory_order_release);
    return true;
  }

  /// Consumer only. Moves the oldest item into `out` and returns true, or returns false if the
  /// ring is empty.
  bool try_pop(T& out) {
    const std::size_t head = head_.load(std::memory_order_relaxed); // Only we write head_.
    if (head == tail_cache_) {
      tail_cache_ = tail_.load(std::memory_order_acquire);
      if (head == tail_cache_) {
        return false;
      }
    }
    out = std::move(slots_[head & mask_]);
    head_.store(head + 1, std::memory_order_release);
    return true;
  }

  /// Producer only, after its last try_push: no more items will arrive (Q4).
  void close() noexcept { closed_.store(true, std::memory_order_release); }

  /// Consumer only. Once this returns true, every item pushed before close() is visible to
  /// try_pop. To terminate, read closed() *before* the final emptiness check:
  ///   c = closed(); drain with try_pop; if (c && drained nothing) stop.
  bool closed() const noexcept { return closed_.load(std::memory_order_acquire); }

  std::size_t capacity() const noexcept { return mask_ + 1; }

private:
  static constexpr std::size_t kCacheLine = 64; // Not hardware_destructive_interference_size:
                                                // GCC warns on it in headers.

  static std::vector<T> make_slots(std::size_t capacity) {
    if (capacity == 0 || (capacity & (capacity - 1)) != 0) {
      throw std::invalid_argument("SpscRing: capacity must be a power of two");
    }
    return std::vector<T>(capacity); // Built once; never resized, so slots never move.
  }

  const std::size_t mask_;
  std::vector<T> slots_;

  alignas(kCacheLine) std::atomic<std::size_t> tail_{0}; ///< Written by the producer.
  alignas(kCacheLine) std::size_t head_cache_ = 0;       ///< Producer's copy of head_.
  alignas(kCacheLine) std::atomic<std::size_t> head_{0}; ///< Written by the consumer.
  alignas(kCacheLine) std::size_t tail_cache_ = 0;       ///< Consumer's copy of tail_.
  alignas(kCacheLine) std::atomic<bool> closed_{false};
};

} // namespace mda
