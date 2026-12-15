# Market Data Aggregator: Requirements and Runtime Model

Status: **implemented** (M1–M8, reviewed per milestone) · Scope: C++17, Linux (POSIX sockets), no third-party runtime dependencies (GoogleTest is used for tests only).

This document says *what* the system must do and *how it runs*: threads, queues, protocols and the path of one tick. [design.md](design.md) explains *why*: the rationale, the alternatives considered, the cost and latency of a tick, and the known gaps.

---

## 1. Goal and shape

The application is modelled on a real market-data aggregator:

```
 simulated sources ──► Feed handlers ──► [MPSC ingest queue] ──► Aggregator ──► [SPSC publish queue] ──► Publisher ──TCP──► downstream clients
 (generator per thread) (1 thread/src)     bounded, blocking      (1 thread)      bounded, lock-free      (1 thread)          (nc, tests, file)
```

- **Feed sources** play the role of vendor feeds (in production, e.g. RFA over the network). ~~Here a feed simulator process serves synthetic quotes over loopback TCP.~~ **Changed in review (DD-22):** the brief allows simulated sources inside the application, so each feed handler owns a seeded **quote generator** that writes synthetic feed lines (§6.4).
- **Feed handlers** each own one simulated source. They generate, parse and validate updates, then enqueue them.
- The **aggregator** is the only owner of all quote state. It keeps the latest quote per (source, instrument), works out the best bid and offer per instrument, and emits changes.
- The **publisher** keeps the latest aggregated view and serves it to external clients over TCP, per instrument: a one-off `SNAPSHOT` or a streaming `SUBSCRIBE`.

```mermaid
flowchart LR
  subgraph APP["mda_aggregator (process)"]
    direction LR
    FH1[FeedHandler A<br/>thread<br/>generator seed+0]
    FH2[FeedHandler B<br/>thread<br/>generator seed+1]
    FH3[FeedHandler C<br/>thread<br/>generator seed+2]
    MQ[["MPSC ingest queue<br/>bounded · mutex+condvar"]]
    AG[Aggregator<br/>thread<br/>owns QuoteBooks]
    SQ[["SPSC publish queue<br/>bounded · lock-free ring"]]
    PB[Publisher<br/>thread<br/>poll loop]
    MAIN[main thread<br/>config · signals · lifecycle]
  end
  C1[client: SNAPSHOT instrument]
  C2[client: SUBSCRIBE instrument]
  FH1 & FH2 & FH3 --> MQ --> AG --> SQ --> PB
  PB -- TCP :9000 --> C1
  PB -- TCP :9000 --> C2
```

---

## 2. Functional requirements

### 2.1 Ingestion
| ID | Requirement |
|---|---|
| FR-1 | ~~The app connects to **N configurable sources**, each a `host:port` with an expected source id.~~ **Changed in review (DD-22):** the app runs **N configurable simulated sources**, each with a source id and its own seeded stream of feed lines. Each source has its own feed-handler thread. |
| FR-2 | Each update carries **source id, instrument id, bid, offer, timestamp** (see the feed protocol in §5.1). |
| FR-3 | ~~If a connection fails or drops, the feed handler retries with bounded backoff until shutdown. The other sources keep running.~~ **Removed in review (DD-22):** the sources are simulated in-process, so there are no connections to retry. |
| FR-4 | A feed handler applies stateless validation (§2.2) before enqueueing. Invalid updates are counted and dropped, and never reach the aggregator. |

### 2.2 Validation rules
Stateless rules, checked in the feed handler (runs in parallel, close to the source):

| Rule | Reject when |
|---|---|
| V-1 format | The line has the wrong number of fields, or a number fails to parse (including trailing garbage). |
| V-2 ids | The source or instrument id is empty, longer than 32 characters, or contains characters outside `[A-Za-z0-9._-]`. |
| V-3 source match | The update's source id differs from the id configured for this source's feed handler (stops one source from spoofing another). |
| V-4 prices | Bid or offer is NaN, infinite or ≤ 0. |
| V-5 crossed | bid > offer. A **locked** quote (bid == offer) is accepted. |
| V-6 timestamp | The timestamp is ≤ 0. |

Stateful rules, checked in the aggregator (they need the stored state):

| Rule | Behaviour |
|---|---|
| V-7 out-of-order | An update older than the stored quote for the same (source, instrument) is dropped and counted. An **equal timestamp replaces the stored quote: the last value received wins** (decided in review). *This is the optional extension; the hook is the timestamp check in `QuoteBook::apply`.* |

**Crossed book across sources (decided in review):** the aggregated book may be crossed across sources (best bid from A > best offer from B). That is valid market information: it is **published as-is and flagged `crossed=1`**, not suppressed.

### 2.3 Aggregation
| ID | Requirement |
|---|---|
| FR-5 | Keep the **latest valid quote per (source, instrument)**. A new valid quote replaces the old one. |
| FR-6 | **Best bid** = highest bid across sources for the instrument. **Best offer** = lowest offer. Each records which source it came from. **Ties (changed in review):** the source holding the best keeps it until another source strictly improves on the price or the holder moves away. If the holder moves away and several sources tie at the new best price, the first source seen for that instrument wins. ~~Ties go to the earliest timestamp, then to the smaller source id.~~ |
| FR-7 | An aggregated update is emitted **only when** the best bid or offer (price or source) for an instrument changes. |
| FR-8 | Instruments are created when their first valid update arrives. Nothing has to be configured in advance. |

### 2.4 Publication and external access
| ID | Requirement |
|---|---|
| FR-9 | The publisher listens on a configurable TCP port (default 9000) ~~on any interface~~ **on 127.0.0.1 (changed in review, DD-23)** and supports several clients at once. A client can use both commands, and can subscribe to several instruments on one connection. |
| FR-10 | ~~`SNAPSHOT` of all instruments and `GET <instrument>`~~ **Removed in review:** not a real-world requirement. It is replaced by the per-instrument commands in FR-11 and FR-16. |
| FR-11 | `SUBSCRIBE <instrument>` sends the instrument's current image (if there is one) and then streams every aggregated update for it. Subscribing to an instrument that has not been seen yet is allowed; data starts when the instrument first appears. A **slow subscriber** ~~whose output buffer goes over its limit (default 1 MiB)~~ **to which a line cannot be sent at once in full (the send would block or is partial, so the kernel's socket send buffer is the limit; changed in review, DD-23)** is disconnected; it must never slow down the aggregator. |
| FR-12 | ~~Snapshot file~~ **Removed in review.** |
| FR-13 | Counters (accepted, rejected per rule, out-of-order, conflated, clients, slow-client disconnects) are kept in `Stats` and printed by `main` at shutdown. They are not exposed through a client command, because clients only have the two commands. |
| FR-17 | **Added in review (DD-25):** an optional **book log** (`--book-log PATH`, off by default) shows that the best bid and offer are computed correctly: after every applied quote, one line with every source's bid and ask for the instrument, the resulting best bid and ask with their sources, and whether the quote changed the best (`changed`, `unchanged`, `out_of_order`). It is a debug aid: writing it is I/O on the aggregator thread, which NFR-4 rules out for normal running, so it is meant for use with `--rate`. |
| FR-16 | `SNAPSHOT <instrument>` returns the instrument's latest aggregated image once (`ERR unknown` if it has never been seen). The connection stays open for more commands. |

### 2.5 Lifecycle
| ID | Requirement |
|---|---|
| FR-14 | SIGINT or SIGTERM starts a **clean shutdown** (§7): no thread left running, no leaked file descriptors, every update already accepted into the ingest queue is aggregated, and exit code 0. |
| FR-15 | Bad configuration (bad port, no sources) fails fast with a message and a non-zero exit code. |

---

## 3. Non-functional requirements
| ID | Requirement |
|---|---|
| NFR-1 | C++17. Builds warning-free with GCC and Clang (`-Wall -Wextra -Wpedantic -Werror`). |
| NFR-2 | Every resource (threads, sockets, fds) is owned through RAII. No raw `new`/`delete`. |
| NFR-3 | No data races: the test suite runs clean under ThreadSanitizer, and also under AddressSanitizer and UndefinedBehaviorSanitizer. |
| NFR-4 | The aggregator thread **never blocks on output** (see the SPSC full policy). It blocks only while the ingest queue is empty. |
| NFR-5 | Target on a dev laptop: ≥ 100k updates/s end to end over loopback with 4 sources, and p99 tick latency (feed handler receive → publisher send) < 1 ms at 10k updates/s. These are goals, measured if the benchmark extension is done. |
| NFR-6 | Core logic (validation, QuoteBook, aggregation, queues) does no I/O and is unit-testable without sockets. |

---

## 4. Threads

| Thread | Count | Owns | Blocks on | Wakes / exits when |
|---|---|---|---|---|
| **main** | 1 | config, every component object, signal mask | `sigwait()` for SIGINT/SIGTERM | A signal arrives → runs the shutdown sequence (§7) and joins all threads |
| **FeedHandler** | 1 per source | its quote generator (DD-22) | `push_for()` in 100 ms slices while the ingest queue is full, so the stop flag is checked; with a rate, a sleep of `1 s / rate` after each line (DD-23 Q7) | It sees the stop flag (`request_stop()`), or it has made `max_lines` lines (§6.4.3) |
| **Aggregator** | 1 | every `QuoteBook` (single owner, **no locks**), the **pending-publish queue** (§6.1) | `pop_batch()` while the ingest queue is empty. If the pending-publish queue is not empty, it waits with a 1 ms timeout instead, so the backlog is flushed even when no ticks arrive | The ingest queue is **closed and drained** and the pending-publish queue is empty |
| **Publisher** | 1 | the listening socket, client sockets, ~~output buffers~~ input buffers, the latest-view cache (no output buffers: each line is sent at once or the client is dropped, DD-23) | `poll()` on its sockets (1 ms timeout, then drains the SPSC queue) | The ring is closed and a drain after reading `closed()` comes back empty (§6.2.2), or `stop()` was called on a ring that was never closed (§6.5.3) |

**Signals:** main blocks SIGINT/SIGTERM **before** starting any thread, so every thread inherits the mask and only main receives the signal, through `sigwait`. No async signal handlers are needed.

**Ownership:** `Application` (on main's stack) owns the queues and the components. Components hold references to queues that outlive them, and destruction runs in the reverse order of construction. Each thread is a `std::thread` member that is joined in `stop()` or in the destructor, whichever comes first.

---

## 5. Protocols

### 5.1 Feed line format (generator → feed handler)
The format of one feed message. Since DD-22 the lines are written by the quote generator inside each feed handler, not received over TCP, but the handler still parses each one as a real feed handler parses a wire message. ASCII, comma-separated (a line ends in `\n` on a stream):

```
<source_id>,<instrument_id>,<bid>,<offer>,<timestamp_ns>\n
e.g.  SRC_A,EURUSD,1.08412,1.08419,1796993406428000000
```
- `timestamp_ns` is the source's event time in nanoseconds since the epoch (int64).
- Lines longer than 256 bytes are rejected and discarded up to the next `\n` (counts as V-1).
- A text format is easy to read in tests and logs. A binary fixed-size frame is the documented production alternative.

### 5.2 Publisher protocol (client ↔ publisher)
The client sends one command per line. Responses are lines. Only two commands exist.

```
> SNAPSHOT EURUSD     < BBO,<seq>,EURUSD,<bid>,<bid_src>,<offer>,<offer_src>,<crossed>,<ts_ns>
                      | ERR unknown EURUSD
> SUBSCRIBE EURUSD    < OK SUBSCRIBE EURUSD
                      < BBO,... (current image, if any)
                      < BBO,... (stream of updates, until disconnect)
> anything else       < ERR bad command
```
Details (decided in review, DD-23 Q2–Q4): commands are upper case with exactly one space, and the instrument must pass the V-2 id rule (`SUBSCRIBE EUR/USD` gets `ERR bad command`). A trailing `\r` is ignored (telnet) and empty lines are ignored (`nc`). A client that sends more than 64 bytes without `\n` is disconnected. `SUBSCRIBE` to an instrument already subscribed replies `OK` and the image again, but the stream is not doubled. A client that cannot take a whole line at once is disconnected (FR-11); its last line may be cut short.
`seq` is a **per-instrument** sequence number. The aggregator increments it every time it computes a new best bid/offer for the instrument. A subscriber sees `seq` increase in steps of 1, unless updates were conflated (§6.1); a gap means intermediate values were replaced by later ones.

---

## 6. Queues

| | **Ingest queue** | **Publish queue** |
|---|---|---|
| Type | MPSC, bounded | SPSC, bounded |
| Producers → consumer | N feed handlers → aggregator | aggregator → publisher |
| Element | `Quote { source, instrument, bid, offer, ts_ns, recv_ns }` | `BestQuoteUpdate { seq, instrument, bid, bid_src, offer, offer_src, crossed, ts_ns, recv_ns }` |
| Capacity (default) | 65 536 | 16 384 (power of two) |
| Implementation | `std::deque`/ring + `std::mutex` + 2 `std::condition_variable`s. Simple and obviously correct; contention is low at the target rates. | Lock-free ring buffer: `std::atomic<size_t>` head and tail, acquire/release ordering, cache-line-padded indices. |
| **When full** | The producer **blocks** (`push` waits on `not_full`). ~~The feed handler stops reading its socket, the kernel TCP buffer fills, and backpressure flows to the source, as with a real feed.~~ The feed handler stops generating until there is space, so **backpressure reaches the source** directly (DD-22; it uses `push_for` in 100 ms slices so it can see the stop flag, §6.4.2). | The aggregator **never blocks**. Updates that don't fit wait in the aggregator's **pending-publish queue** and are conflated per instrument, then **published in order once the ring has space** (§6.1). |
| When empty | The consumer **blocks** on `not_empty` until a producer pushes or the queue is closed. `pop_batch(max=512)` drains several updates per wake-up. | The publisher sees nothing on its 1 ms poll tick and services its sockets. |
| Close / shutdown | `close()`: later pushes fail, and `pop_batch` returns the remaining items and then signals *closed*. | The aggregator calls the ring's `close()` (release) after its last push (DD-20 Q4). The publisher exits when it sees `closed()` and then an empty ring (§6.2.2). |

**Why these choices:**
- **Ingest is mutex-based:** a lock-free MPSC queue is hard to get right. The mutex queue is easy to review, and batch-popping spreads the lock cost over many updates. A lock-free MPSC is a drop-in later behind the same interface.
- **SPSC is lock-free:** with one producer and one consumer the algorithm is small and well understood, and it keeps the aggregator's output path free of syscalls.
- **Different full policies:** blocking on input preserves every update and pushes back on the source. On output, freshness matters more than completeness, so we conflate instead of stalling the aggregator.

### 6.1 Conflation and publish order (decided in review)

The aggregator owns a **pending-publish queue**: a FIFO of instruments (`std::deque<InstrumentId>`) plus the latest pending update for each instrument (`std::unordered_map<InstrumentId, BestQuoteUpdate>`).

**Rules:**
1. **Order is preserved.** Once anything is pending, new updates **never overtake** it: they go through the pending queue too, not straight to the ring. The publisher therefore receives updates in the order the aggregator computed them, apart from conflation.
2. **Conflation keeps the slot.** If an instrument already has a pending update, the new update **replaces the value in place** and keeps the instrument's position in the FIFO. Moving it to the back would let a busy instrument be pushed back over and over and never published.
3. **When it is flushed:** the aggregator moves pending entries into the ring, from the front, for as long as `try_push` succeeds. It does this (a) before processing each ingest batch, (b) after each batch, and (c) on a 1 ms timeout when the ingest queue is idle but something is pending. Flushing stops at the first failed `try_push`, so order is kept.
4. **Bounded:** at most one pending entry per instrument, so the backlog never grows beyond the number of instruments.
5. **Visible:** each conflation increments `Stats::conflated`. Subscribers see it as a gap in the per-instrument `seq`.
6. **Shutdown:** the aggregator flushes the pending queue until it is empty (the publisher is still draining the ring at that point) before closing the ring (`close()`, DD-20 Q4).

Example: the ring is full. Updates arrive in this order: EURUSD(seq 7), GBPUSD(seq 3), EURUSD(seq 8). The pending queue then holds [EURUSD→8, GBPUSD→3]. When space frees, the ring receives EURUSD seq 8, then GBPUSD seq 3. EURUSD seq 7 was conflated away.

### 6.2 Queue design (M4, decided in review: DD-20)

Both queues are header-only templates in `include/mda/queue/`, namespace `mda`. They know nothing about quotes, do no I/O and start no threads (NFR-6). The open points in §6.2.3 were decided in review before any code was written: every recommendation was accepted (DD-20).

#### 6.2.1 `BoundedMpscQueue<T>` (ingest)

```cpp
enum class PopStatus { kItems, kTimeout, kClosed };

template <class T> class BoundedMpscQueue {
public:
  explicit BoundedMpscQueue(std::size_t capacity);   // throws std::invalid_argument if 0
  // Not copyable, not movable (threads hold references to it).

  bool push(T&& item);          // blocks while full; false if closed (item not moved from)
  PopStatus pop_batch(std::vector<T>& out, std::size_t max);                 // blocks while empty
  PopStatus pop_batch_for(std::vector<T>& out, std::size_t max,
                          std::chrono::nanoseconds timeout);                  // waits at most timeout
  void close();                 // idempotent; wakes every waiting producer and the consumer

  std::size_t capacity() const noexcept;
  std::size_t waiting_producers() const;   // threads blocked in push (see tests, §6.2.4)
  bool consumer_waiting() const;           // consumer blocked in pop_batch[_for]

private:
  mutable std::mutex mutex_;
  std::condition_variable not_empty_;      // consumer waits here
  std::condition_variable not_full_;       // producers wait here
  std::deque<T> items_;                    // size() <= capacity_
  const std::size_t capacity_;
  bool closed_ = false;
  std::size_t waiting_producers_ = 0;
  bool consumer_waiting_ = false;
};
```

Pseudocode (every field above is guarded by `mutex_`):

```
push(item):
  lock
  if items_.size() == capacity_ and not closed_:
    ++waiting_producers_
    not_full_.wait(lock, until: items_.size() < capacity_ or closed_)
    --waiting_producers_
  if closed_: return false                 # item untouched; the caller still owns it
  items_.push_back(move(item))
  unlock
  not_empty_.notify_one()                  # only one consumer, so notify_one is enough
  return true

pop_batch(out, max)            = pop_impl(out, max, deadline = none)
pop_batch_for(out, max, t)     = pop_impl(out, max, deadline = steady_clock::now() + t)

pop_impl(out, max, deadline):
  out.clear()                              # keeps capacity: no allocation in steady state
  lock
  if items_.empty() and not closed_:
    consumer_waiting_ = true
    wait on not_empty_ until (not items_.empty() or closed_), or the deadline passes
    consumer_waiting_ = false
  if items_.empty():
    return closed_ ? kClosed : kTimeout
  was_full = (items_.size() == capacity_)
  move min(max, items_.size()) items from the front of items_ into out
  unlock
  if was_full: not_full_.notify_all()      # k slots freed can unblock up to k producers
  return kItems

close():
  lock; closed_ = true; unlock
  not_full_.notify_all()                   # blocked producers return false
  not_empty_.notify_all()                  # consumer drains what is left, then sees kClosed
```

Semantics:
- **Never drops:** `push` either enqueues (true) or reports closed (false). It never discards an item silently.
- **Drain after close:** after `close()`, `pop_batch` keeps returning `kItems` until the queue is empty, then `kClosed` on every call. Close does not discard anything already accepted (FR-14).
- **Waits use predicates**, so spurious wake-ups are harmless. The timed wait uses `steady_clock`.
- **Notifications are sent after unlocking**, so the woken thread does not immediately block on the mutex. This is safe because the queue outlives every thread that uses it (§4, Ownership).
- **FIFO:** items come out in the order the pushes acquired the mutex. Items from one producer keep their order.

How the aggregator will use it (M5):
```
loop:
  status = pending.empty() ? q.pop_batch(batch, 512) : q.pop_batch_for(batch, 512, 1ms)
  flush pending; process batch; flush pending
  if status == kClosed: break              # then flush pending until empty, close the ring (§7)
```

#### 6.2.2 `SpscRing<T>` (publish)

```cpp
template <class T> class SpscRing {
public:
  explicit SpscRing(std::size_t capacity);  // throws std::invalid_argument unless a power of two >= 1

  bool try_push(T& item);       // producer only; moves from item ONLY when it returns true
  bool try_pop(T& out);         // consumer only; false if empty
  void close() noexcept;        // producer only, after its last push
  bool closed() const noexcept; // consumer: acquire; see "Termination" below
  std::size_t capacity() const noexcept;

private:
  static constexpr std::size_t kCacheLine = 64;
  const std::size_t mask_;                         // capacity - 1
  std::vector<T> slots_;                           // capacity slots, never resized (Q5)
  alignas(kCacheLine) std::atomic<std::size_t> tail_{0};   // written by producer
  alignas(kCacheLine) std::size_t head_cache_ = 0;          // producer's copy of head_
  alignas(kCacheLine) std::atomic<std::size_t> head_{0};   // written by consumer
  alignas(kCacheLine) std::size_t tail_cache_ = 0;          // consumer's copy of tail_
  alignas(kCacheLine) std::atomic<bool> closed_{false};
};
```

`head_` and `tail_` are **free-running counters** (never masked). The slot is `index & mask_`. The ring holds `tail - head` items, so it is empty when `tail == head` and full when `tail - head == capacity`. Every slot is usable (no wasted slot). Unsigned subtraction stays correct when the counters wrap, because the capacity is a power of two.

Pseudocode:

```
try_push(item):                                    # producer thread
  t = tail_.load(relaxed)                          # only the producer writes tail_
  if t - head_cache_ == capacity:
    head_cache_ = head_.load(acquire)              # consumer may have freed slots
    if t - head_cache_ == capacity: return false   # full: item untouched
  slots_[t & mask_] = move(item)
  tail_.store(t + 1, release)                      # publishes the slot write
  return true

try_pop(out):                                      # consumer thread
  h = head_.load(relaxed)                          # only the consumer writes head_
  if h == tail_cache_:
    tail_cache_ = tail_.load(acquire)              # sees the slot written before tail_ moved
    if h == tail_cache_: return false              # empty
  out = move(slots_[h & mask_])
  head_.store(h + 1, release)                      # slot may now be reused by the producer
  return true

close():  closed_.store(true, release)
closed(): return closed_.load(acquire)
```

Why it is correct:
- **Slot hand-over:** the producer writes the slot, then `tail_.store(release)`. The consumer's `tail_.load(acquire)` that sees the new tail also sees the slot. The reverse holds for `head_`: the consumer finishes moving out of the slot before `head_.store(release)`, so the producer never overwrites a slot that is still being read.
- **Cached indices:** each side re-reads the other side's index only when its cached copy says full or empty. In the common case `try_push` and `try_pop` touch only their own cache lines.
- **Padding:** `tail_`, `head_` and the caches are on separate cache lines to avoid false sharing between the two threads. 64 bytes is used instead of `std::hardware_destructive_interference_size`, which GCC warns about in headers (`-Winterference-size`) and older libc++ lacks.
- **Requirements on T:** default-constructible and move-assignable (slots are pre-built), and not `bool` (`std::vector<bool>` packs slots into shared bytes; a `static_assert` rejects it). `BestQuoteUpdate` qualifies. A moved-from slot keeps its string capacity, so reuse allocates less.
- **The contract from M3 (`PendingPublishQueue`)** is met: `try_push(T&)` moves only on success, so the aggregator passes `[&](BestQuoteUpdate& u) { return ring.try_push(u); }`.

**Termination (publisher side, §7):** the producer calls `close()` after its last `try_push`. The consumer must read `closed()` **before** its final emptiness check:
```
loop:
  c = ring.closed()                 # acquire: every push before close() is now visible
  drained = drain ring with try_pop
  if c and drained == 0: break      # nothing can arrive after close()
```
Reading `closed()` after an empty `try_pop` would race: the producer could push and close between the two reads, and the last item would be lost.

#### 6.2.3 Open questions (decided in review: all recommendations accepted, DD-20)

| # | Question | Options | Recommendation |
|---|---|---|---|
| Q1 | How does `pop_batch` report "timed out" versus "closed"? | (a) `PopStatus` enum `{kItems, kTimeout, kClosed}`; (b) return the count, with a separate `closed()` query; (c) `std::optional<std::size_t>` | **(a).** The three outcomes are distinct and the aggregator acts differently on each. With (b) the caller needs a second locked call to tell timeout from closed. |
| Q2 | One `pop_batch` with an optional timeout, or two functions? | (a) `pop_batch(out, max)` and `pop_batch_for(out, max, timeout)`; (b) one function with `std::optional<nanoseconds>` | **(a).** Mirrors `wait` / `wait_for` in the standard library; the blocking call cannot return `kTimeout`. |
| Q3 | What does a producer blocked in `push` get when `close()` is called? | (a) it wakes and returns false, item not enqueued; (b) it stays blocked until there is space, then enqueues | **(a).** Otherwise a producer can stay blocked forever if the consumer has already stopped. In our shutdown order (§7) the feed handlers are joined before `close()`, so no accepted update is lost. |
| Q4 | Where does the publisher's `done` flag live? | (a) in the ring (`close()`/`closed()`), tested in M4; (b) a separate `std::atomic<bool>` in the engine (M5) | **(a).** It is part of the hand-over protocol between the two threads, and the ordering rule above is easier to get wrong than to test in M4. It mirrors the MPSC `close()`. |
| Q5 | Ring storage | (a) `std::unique_ptr<T[]>` of default-constructed slots; (b) raw aligned storage with placement new and manual destruction | **(a).** No manual lifetime management and no raw `new`/`delete`. The cost is that T must be default-constructible, which holds for our element types. *Implementation note:* clang-tidy flags `T[]` as a C-style array, so the slots are a `std::vector<T>` built once and never resized. Same idea (pre-built slots, no manual lifetime); `bool` is ruled out by a `static_assert`. |
| Q6 | Cached opposite index in the ring | (a) include `head_cache_`/`tail_cache_`; (b) plain head/tail only | **(a).** About six lines more, and it removes most cross-core cache-line traffic. The correctness argument is the same. |
| Q7 | Wait counters (`waiting_producers()`, `consumer_waiting()`) in the MPSC public interface | (a) keep them, documented as observability (usable later for a "producer blocked" stat); (b) test-only hook (friend class or `#ifdef`); (c) no hook, tests rely on sleeps | **(a).** They make the blocking tests deterministic (§6.2.4) at the cost of one increment on the already-slow blocking path. (c) is flaky and is ruled out by the brief for this milestone. |
| Q8 | MPSC storage | (a) `std::deque<T>` bounded by a count; (b) pre-allocated ring of `T` | **(a).** Simplest; `Quote` holds strings, so per-item allocation happens anyway. (b) is a later optimisation behind the same interface. |
| Q9 | Zero or non-power-of-two capacity | (a) throw `std::invalid_argument` from the constructor; (b) round up to the next power of two | **(a).** Fail fast. The CLI (FR-15) validates the value before constructing the queue, so the user gets a clear message. |

#### 6.2.4 Tests (`tests/unit/queue/`)

**How a test shows that a thread is blocked, without sleeps** (`all_block_until_woken` in `tests/unit/thread_helpers.hpp`). The test starts the thread, then spins (with `std::this_thread::yield()`) until `waiting_producers() == 1` or `consumer_waiting()` is true. Those counters change under the mutex right before `wait`, and `wait` releases the mutex atomically, so once the test sees them the thread is inside `wait` and its predicate is false. The test then checks that the thread has not finished (an `std::atomic<bool>` it sets on return). That is a fact, not a timing guess: the thread cannot return until the test changes the queue. Spurious wake-ups re-check the predicate and wait again. The test then pushes, pops or closes, joins the thread and checks the result. No test waits on a sleep for correctness; a spin has no fixed timeout, and ctest's 120 s timeout catches a hang.

`BoundedMpscQueue` (named rows):
- **Single-threaded table** (each row is a named sequence of push / pop_batch / pop_batch_for(0) / close steps with the expected result per step): FIFO order; `max` limits the batch; `out` is cleared first; `pop_batch_for` with zero timeout on an empty open queue returns `kTimeout`; push after close returns false and the item is not moved from; drain after close (`kItems` until empty, then `kClosed` on every later call); `close()` twice; capacity 1.
- Constructor with capacity 0 throws.
- **Blocking when empty:** `ConsumerBlocksWhenEmpty_WokenByPush` (`kItems` with that item); `ConsumerBlocksWhenEmpty_WokenByClose` (`kClosed`); `TimedPopWokenByPushBeforeDeadline` (10 s timeout, returns `kItems` long before it).
- **Blocking when full:** `ProducerBlocksWhenFull_WokenByPop` (its item is enqueued after the popped ones); `ProducerBlocksWhenFull_WokenByClose` (returns false, item not enqueued); `OnePopBatchWakesAllBlockedProducers` (capacity 4, four blocked producers, one `pop_batch(4)`: all four complete, which checks `notify_all`).
- **N-producer stress:** 4 producers × 50 000 items, capacity 64 so producers block often. Each item is `(producer, i)`. The consumer checks that each producer's `i` is strictly increasing with no gaps and that the total is exact. Close after joining the producers, then drain.

`SpscRing` (named rows):
- **Constructor table:** 0, 3, 6 throw; 1, 2, 1024 accepted and `capacity()` matches.
- **Full/empty:** `try_pop` on empty is false and leaves the output unchanged; fill to capacity; `try_push` on full returns false **and leaves the item unchanged** (a long `std::string` that would be empty if moved from); one pop makes room for exactly one push.
- **Wrap-around (table):** capacities 1, 4, 4, 8 with batches 1, 3, 4, 5, for 1000 push-then-pop laps each, so the counters pass many multiples of the capacity. Order is checked every lap, a full ring must refuse a push, and the ring must be empty after each lap.
- **1×1 ordering stress:** 1 000 000 sequential `uint64_t` through a ring of capacity 16 (often full and often empty); the consumer checks each value equals the expected next one. A second, smaller run with a `std::string` payload checks non-trivial moves under TSAN.
- **Termination:** the producer pushes N items and calls `close()`; the consumer uses the loop from §6.2.2 and must receive all N.

All of these run under the `debug`, `asan` and `tsan` presets.

**CMake:** a new `mda_queue` INTERFACE library (include dir plus `Threads::Threads`). `mda_core` does not need it; the tests link it and add `tests/unit/queue/*.cpp` to `mda_tests`. The headers are compiled, warned on (`-Werror`) and clang-tidied through the test translation units, since `HeaderFilterRegex` covers `include/`.

### 6.3 Aggregator engine design (M5, decided in review: DD-21)

M5 wires the M3 core (`QuoteBooks`, `PendingPublishQueue`) to the M4 queues. The work is split along the area rule (NFR-6, roadmap §2): everything that decides *what* to publish is in `core` and runs without threads; `engine` only adds the thread and the queues. The open points in §6.3.4 were decided in review before any code was written: every recommendation was accepted (DD-21).

| Class | Area | Threads | Role |
|---|---|---|---|
| `Stats` | `core` (`stats.hpp`) | none: atomics only | FR-13 counters, shared by reference with every thread that updates them (§6.3.1) |
| `AggregatorCore` | `core` (`aggregator_core.hpp`) | none | Owns `QuoteBooks` and `PendingPublishQueue`. `process(batch)` and `flush()`. It knows no ring type: it takes the `try_push` callable as `PendingPublishQueue` does (M3), so `core` does not depend on `queue` |
| `Aggregator` | `engine` (`aggregator.hpp/.cpp`) | 1 | Owns an `AggregatorCore` and the thread. Connects it to `BoundedMpscQueue<Quote>` and `SpscRing<BestQuoteUpdate>` |

**CMake:** `AggregatorCore` is header-only (its constructor is inline too) and is part of `mda_core`'s include tree. A new `mda_engine` static library (`src/engine/aggregator.cpp`) links `mda_core`, `mda_queue` and `Threads::Threads`. `mda_tests` links `mda_engine`.

#### 6.3.1 `Stats` (core)

```cpp
/// One monotonic counter, safe to update from any thread.
class Counter {
public:
  void add(std::uint64_t n = 1) noexcept { value_.fetch_add(n, std::memory_order_relaxed); }
  std::uint64_t get() const noexcept { return value_.load(std::memory_order_relaxed); }
private:
  std::atomic<std::uint64_t> value_{0};
};

inline constexpr std::size_t kRejectReasonCount = 7;   // RejectReason::None .. Timestamp

/// FR-13 counters, grouped by the thread that writes them. Not copyable or movable (atomics).
struct Stats {
  struct alignas(64) Ingest {                          // feed handlers (M6)
    Counter accepted;                                  // passed V-1..V-6 and pushed to the ingest queue
    std::array<Counter, kRejectReasonCount> rejected;  // indexed by RejectReason; [None] unused
  } ingest;
  struct alignas(64) Aggregation {                     // aggregator thread only (M5)
    Counter processed;      // quotes popped and applied to the books, out-of-order ones included
    Counter out_of_order;   // V-7
    Counter emitted;        // BestQuoteUpdates computed (FR-7)
    Counter published;      // accepted by the publish ring
    Counter conflated;      // replaced a pending update (§6.1 rule 5)
  } aggregation;
  struct alignas(64) Publication {                     // publisher (M7)
    Counter clients;        // client connections accepted
  } publication;
};
```

**How it is thread-safe:**
- Every counter is a `std::atomic<std::uint64_t>` and changes only through `fetch_add`, which is an atomic read-modify-write. Several feed handlers adding to `accepted` at once cannot lose an increment.
- `relaxed` ordering is enough because no thread reads a counter to decide whether *other* data is visible. The final printout (M8) runs after every thread has been joined, and `join()` gives happens-before, so it sees the final values. Tests may read a counter while threads run: the value is a recent one, and no test uses it to conclude anything about other data (the queues have their own synchronisation).
- **False sharing:** the three groups sit on separate cache lines, so the aggregator's writes do not bounce the line the feed handlers write. The feed handlers still share `accepted` (one contended `fetch_add` per quote). That is cheap at the target rates. Per-thread counters summed after the joins are the upgrade if profiling shows a cost (Q2).
- The aggregator tallies its counters locally during a batch and adds each once per batch (zero adds are skipped).

**Invariants** (checked by the tests): while running, `emitted == published + conflated + pending`. After shutdown the pending queue is empty, so `emitted == published + conflated`; and `processed` equals the number of quotes pushed into the ingest queue (`ingest.accepted` from M6 on).

#### 6.3.2 `AggregatorCore` (core, no threads)

```cpp
class AggregatorCore {
public:
  explicit AggregatorCore(Stats& stats);              // stats must outlive the core

  /// Applies the quotes in order and publishes every update they produce (§6.1).
  /// Moves from the quotes; the caller reuses the vector (pop_batch clears it).
  template <class TryPush> void process(std::vector<Quote>& batch, TryPush try_push);

  /// Hands pending updates to try_push, oldest first, until it refuses one. Returns how many.
  template <class TryPush> std::size_t flush(TryPush try_push);

  bool has_pending() const noexcept;
  std::size_t pending_size() const noexcept;
  const QuoteBooks& books() const noexcept;           // for tests and final checks

private:
  QuoteBooks books_;
  PendingPublishQueue pending_;
  Stats& stats_;
};
```
`TryPush` is the M3 contract: `bool try_push(BestQuoteUpdate&)`, which may move from the update only when it returns true. The engine passes `[this](BestQuoteUpdate& u) { return out_.try_push(u); }`; the core tests pass a real `SpscRing` of capacity 1 or 2.

```
process(batch, try_push):
  published = out_of_order = emitted = conflated = 0
  counted = [&](u): if try_push(u): ++published; return true
                    return false
  pending_.flush(counted)                         # §6.1 rule 3(a), see Q6
  for quote in batch:                             # in arrival order
    r = books_.apply(move(quote))                 # V-7 is checked inside the book
    if r.status == OutOfOrder:   ++out_of_order   # dropped
    elif r.status == BestChanged:                 # FR-7: price or source changed (DD-18)
      ++emitted
      if pending_.publish(move(*r.update), counted):   # flushes first; never overtakes (rule 1)
        ++conflated                               # replaced in place, kept its slot (rule 2)
  pending_.flush(counted)                         # §6.1 rule 3(b)
  stats_.aggregation.processed += batch.size(); out_of_order, emitted, published, conflated likewise

flush(try_push):                                  # rule 3(c) and shutdown
  n = pending_.flush(try_push)
  stats_.aggregation.published += n
  return n
```

#### 6.3.3 `Aggregator` (engine, one thread)

```cpp
class Aggregator {
public:
  static constexpr std::size_t kMaxBatch = 512;                    // §6
  static constexpr std::chrono::milliseconds kFlushInterval{1};    // §4

  Aggregator(BoundedMpscQueue<Quote>& in, SpscRing<BestQuoteUpdate>& out, Stats& stats);
  ~Aggregator();                    // calls stop()
  // Not copyable, not movable: the thread uses `this`.

  void start();                     // starts the thread; std::logic_error if already started
  void stop();                      // closes `in`, joins the thread; idempotent; no-op if never started
  const AggregatorCore& core() const noexcept;   // read only after stop() has returned

private:
  void run();
  BoundedMpscQueue<Quote>& in_;     // the queues outlive the aggregator (§4, Ownership)
  SpscRing<BestQuoteUpdate>& out_;
  AggregatorCore core_;
  std::thread thread_;              // last member
};
```

```
run():                                            # aggregator thread
  push  = [&](u): return out_.try_push(u)
  batch = vector<Quote>, reserved kMaxBatch
  loop:
    status = core_.has_pending() ? in_.pop_batch_for(batch, kMaxBatch, kFlushInterval)
                                 : in_.pop_batch(batch, kMaxBatch)   # blocks only on input (NFR-4)
    if status == kItems:   core_.process(batch, push)
    if status == kTimeout: core_.flush(push)      # idle, but something is pending (rule 3c)
    if status == kClosed:  break                  # closed AND drained: every accepted quote applied
  # Shutdown (§6.1 rule 6, §7). The publisher is still draining the ring.
  while core_.has_pending():
    if core_.flush(push) == 0: this_thread::yield()   # ring full: give the publisher time (Q5)
  out_.close()                                    # after the last try_push, on the same thread

stop():                                           # main thread (or the destructor)
  if not thread_.joinable(): return
  in_.close()                                     # idempotent; §7 has already joined the feed handlers (Q4)
  thread_.join()
```

Why it is correct:
- **Nothing accepted is lost (FR-14):** `pop_batch` returns `kClosed` only when the queue is closed *and* empty (M4), so every quote pushed before `close()` reaches `process`.
- **The aggregator never blocks on output (NFR-4):** its only blocking call is the input pop. Ring pushes are `try_push`. The one wait on output is the shutdown loop, after the input has closed.
- **The publisher sees everything:** `out_.close()` comes after the last `try_push` on the same thread. A consumer that follows the §6.2.2 rule (read `closed()`, then drain) therefore gets every update before it stops.
- **Order:** every update goes through `PendingPublishQueue::publish` or `flush`, which keep FIFO order and stop at the first refusal (§6.1).
- **Shared state:** `in_.close()` from main is thread-safe (mutex). `core()` is read after `join()`, which gives happens-before. `Stats` as in §6.3.1.
- **Wording:** §6 (close/shutdown row), §6.1 rule 6 and the §7 diagram said "set `done`". Since DD-20 Q4 that is the ring's `close()`; they now say so.

#### 6.3.4 Open questions (decided in review: all recommendations accepted, DD-21)

| # | Question | Options | Recommendation |
|---|---|---|---|
| Q1 | Where does `process(batch)` live? | (a) `AggregatorCore` in `core` (books, pending queue, counters; takes `try_push`) plus a thin `Aggregator` thread in `engine`; (b) one `engine::Aggregator` with a public `process()` that pushes straight into the real ring | **(a).** NFR-6 lists aggregation as core logic. The core stays free of threads and of the `queue` area, like `PendingPublishQueue` in M3. The engine class is left with only the loop and shutdown, which is what its tests cover. |
| Q2 | How is `Stats` made thread-safe? | (a) one shared `Stats` of relaxed atomic counters, grouped by writer on separate cache lines; (b) each component keeps plain counters, and main sums them after the joins; (c) a struct behind a mutex | **(a).** One object passed by reference, no merge code, and tests can read it while threads run. A contended `fetch_add` on `accepted` costs little at about 100k/s. (b) is the upgrade if profiling shows contention. (c) puts a lock on the feed handlers' hot path for no gain. |
| Q3 | Counters beyond the FR-13 list (`processed`, `emitted`, `published`) | (a) add them; (b) only the FR-13 list | **(a).** They give invariants the tests can check (`processed` = quotes pushed, `emitted` = `published` + `conflated`), the M8 end-to-end test can reuse them, and they are useful in the shutdown printout. |
| Q4 | Who closes the ingest queue on `stop()`? | (a) `Aggregator::stop()` closes it, then joins; (b) the caller must close it, and `stop()` only joins | **(a).** The destructor needs it anyway: joining a thread blocked in `pop_batch` on an open queue would hang. The §7 order joins the feed handlers first, so nothing is lost. `Application` may still call `close()` itself; it is idempotent. |
| Q5 | Shutdown flush while the ring stays full | (a) retry with `yield()` until the pending queue is empty, with no limit; (b) give up after a deadline and count the dropped updates | **(a).** §7 keeps the publisher draining until the ring is closed, so this ends within about one publisher tick (1 ms), and at most one update per instrument is pending. (b) would drop updates in a normal shutdown. If the publisher is gone, (a) hangs: a bug in the shutdown order that a test would show as a timeout. |
| Q6 | Explicit flush before each batch | (a) keep it; (b) drop it, because `publish()` already flushes before each update and the after-batch flush covers batches that emit nothing | **(a).** One call, and it matches the wording of §6.1 rule 3 and the §8 diagram. *Honest note:* it cannot be observed from outside, so no test can tell (a) from (b). |
| Q7 | When does the thread start? | (a) an explicit `start()`; (b) in the constructor | **(a).** `Application` (M8) can build every component, then start them from downstream to upstream (publisher, aggregator, feed handlers). Tests can construct without starting. |
| Q8 | An exception escaping the thread (e.g. `std::bad_alloc`) | (a) not caught: `std::terminate`; (b) caught in `run()`, recorded, and the ring closed so the publisher exits | **(a).** The books may be half-updated and cannot be trusted, so failing fast is the honest outcome. Listed in §12 as a known limitation. (b) needs an error channel to main that nothing else uses yet. |

#### 6.3.5 Tests

**`tests/unit/core/aggregator_core_test.cpp`: no threads.** A real `SpscRing<BestQuoteUpdate>` of capacity 1 or 2, drained by the test thread. A scenario table (named rows, as in M3): each row is a ring capacity plus a sequence of steps, `Batch{quotes}`, `Pop{expected updates}` (instrument, seq, bid, bid_src, offer, offer_src) or `Flush{expected count}`. After every step the checker compares `processed`, `out_of_order`, `emitted`, `published`, `conflated` and `pending_size()` with the row, and asserts `emitted == published + conflated + pending`.
- `FirstQuoteEmitsSeq1`.
- `WorseQuoteFromAnotherSourceEmitsNothing` (FR-7).
- `SourceChangeAtSamePriceEmits` (DD-18).
- `OutOfOrderDroppedAndCounted` (V-7): no update and `out_of_order` = 1; then an equal timestamp replaces and emits.
- `QuotesInOneBatchApplyInOrder`: two quotes from one source in one batch, the later one wins.
- `SpecExample_6_1`: capacity 1. EURUSD is first advanced to seq 6 and GBPUSD to seq 2 (each update drained), then the ring is filled. The batch EURUSD(7), GBPUSD(3), EURUSD(8) leaves pending [EURUSD→8, GBPUSD→3] with `conflated` = 1. Pop and flush then give EURUSD seq 8, then GBPUSD seq 3: a subscriber sees EURUSD jump from 6 to 8.
- `NewUpdateDoesNotOvertakePending`: capacity 1, pending [EURUSD], the ring is popped (one free slot), then a batch with a GBPUSD change: the ring gets EURUSD first and GBPUSD becomes pending (rule 1).
- `PendingFlushedByBatchWithoutUpdates`: pending [EURUSD], the ring is popped, then a batch whose quote changes nothing: EURUSD is in the ring after `process` (rule 3).
- `FlushOnlyWhenRingHasSpace`: `Flush` on a full ring returns 0. After a pop it returns 1 (the core half of rule 3c).
- `EmptyBatchOnlyFlushes`.
- **Scripted ring** (added during implementation): two tests whose `try_push` answers come from a list, so the ring can gain space *in the middle of a batch*, as it does when the publisher drains concurrently. With a real ring and one thread that cannot happen, so the table alone could not catch an update that skips the pending queue. `NewUpdateDoesNotOvertakeWhenSpaceAppearsMidBatch` (rule 1) and `AfterBatchFlushUsesSpaceFreedDuringBatch` (rule 3b).
- **Mutation check** (temporary, not committed), and what caught each mutation:

  | Mutation | Caught by |
  |---|---|
  | Drop both batch flushes | `PendingFlushedByBatchWithoutUpdates`, `EmptyBatchOnlyFlushes` |
  | Drop the after-batch flush (3b) | `AfterBatchFlushUsesSpaceFreedDuringBatch` (the table alone did not catch it) |
  | Drop the before-batch flush (3a) | Only the same scripted test, because its script counts calls. It is not a behaviour change (Q6) |
  | Push straight to the ring when it has space (overtaking) | `NewUpdateDoesNotOvertakeWhenSpaceAppearsMidBatch`, `DrainsEverythingOnClose` (the table alone did not catch it) |
  | Do not count conflations | `SpecExample_6_1`, `DrainsEverythingOnClose` |
  | `pop_batch` instead of `pop_batch_for` while pending | `TimeoutFlushesPendingWithoutNewQuotes` (at its 10 s deadline) |
  | Close the ring without the shutdown flush | `CloseFlushesPendingBeforeClosingRing` |

**`tests/unit/engine/aggregator_test.cpp`: real queues and threads.** No sleeps. Waits spin with `yield()` on an observable condition, and every spin has a 10 s deadline that *fails* the test rather than hanging it.
- `DrainsEverythingOnClose` (stress): ingest capacity 64, ring capacity 8, so producers block, updates are pending and conflate, and the shutdown flush has work to do. 4 producer threads, each one source, push 20 000 quotes round-robin over 3 instruments, with increasing timestamps and prices distinct per source. One consumer thread drains the ring with the §6.2.2 termination loop. It checks that `seq` strictly increases per instrument and keeps the last update per instrument. The test joins the producers, calls `stop()` and joins the consumer. Checks: the consumer stopped (the ring was closed); `processed` = 80 000; `out_of_order` = 0; `emitted == published + conflated`; updates received = `published`; and per instrument, the last update's bid is the highest of the sources' last bids, its offer the lowest of their last offers, and its `seq` equals the book's `seq()` (read through `core()` after `stop()`).
- `TimeoutFlushesPendingWithoutNewQuotes` (rule 3c): ring capacity 1, no consumer thread. Push one EURUSD and one GBPUSD quote **before** `start()`, so the first `pop_batch` takes both in one batch: EURUSD fills the ring and GBPUSD stays pending. `consumer_waiting()` can become true only after that batch, because the queue was never empty before it. The test spins until it is true: the aggregator has finished `process` and is waiting. The test then pops EURUSD and pushes **nothing**. GBPUSD must still arrive, and only the timed wait can deliver it, since no quote arrives and `close()` is not called. Mutation check: replacing `pop_batch_for` with `pop_batch` makes this test fail at its deadline.
- `CloseFlushesPendingBeforeClosingRing` (rule 6): ring capacity 1, no consumer thread. Quotes for 3 instruments are pushed before `start()`. Once `consumer_waiting()`, a helper thread calls `stop()`, which cannot finish yet because the ring is full. The test pops the three updates (spinning on `try_pop`) and checks their order. Right after the first pop, `closed()` must be false: the ring holds one update, so at least one is still pending. After the helper has joined, `closed()` is true and the ring is empty.
- `AggregatorLifecycle` (four small named tests rather than a table, because each needs a different set-up): `stop()` without `start()` is a no-op; `stop()` twice; destruction without `stop()` while the thread is blocked on an empty queue returns (the destructor closes and joins); `start()` twice throws.

All run under the `debug`, `asan` and `tsan` presets.

### 6.4 Simulated sources and feed handler design (M6, decided in review: DD-22)

M6 connects the sources to the ingest queue (`BoundedMpscQueue<Quote>`, M4) and fills `Stats::ingest` (M5). The brief allows the sources to be simulated inside the application ("Sources may be simulated within the application. External network connectivity … not required. Use synthetic data only."). So each source is **a feed-handler thread that generates its own quotes**: a seeded generator writes lines in the §5.1 feed format, and the thread parses and validates them, then pushes them as a real feed handler would after receiving them (DD-22).

**Dropped in review (DD-22), to keep the application small and easy to review:**
- A separate simulator process (`mda_feed_sim`) connected over loopback TCP: an RAII `Fd`, TCP helpers, a line framer, reconnect with backoff (FR-3). The publisher's TCP side (FR-9, FR-11, FR-16) is decided at M7.
- After the first implementation: pacing to a configured rate (a `Pacer` with 1 ms ticks), a mean-reverting random walk for prices, eight generated kinds of invalid line, and `Stats` updates batched per tick. They were replaced by the simpler choices below.

| Class | Area | Threads | Role |
|---|---|---|---|
| `QuoteGenerator` | `sim` (`quote_generator.hpp/.cpp`) | none, no I/O | One seeded stream of feed lines for one source; each line is tagged with the rule it breaks (Q5, Q6) |
| `BoundedMpscQueue::push_for` | `queue` | none | **New:** a push that waits at most a timeout (Q1) |
| `FeedHandler` | `engine` (`feed_handler.hpp/.cpp`) | 1 per source | Generates, parses, validates, stamps `recv_ns`, pushes (FR-1, FR-2, FR-4) |

**Dependencies:** `sim` → `core` (the line format, `RejectReason`). `engine` → `core`, `queue`, `sim`. `sim` starts no threads and does no I/O, so it is unit-tested like `core`.
**CMake:** a new static library `mda_sim` (`src/sim/quote_generator.cpp`, links `mda_core`). `mda_engine` adds `feed_handler.cpp` and links `mda_sim`. The placeholder `apps/mda_feed_sim.cpp` and its target are deleted. Tests stay in `mda_tests` (no sockets).

#### 6.4.1 `sim`: `QuoteGenerator`

```cpp
struct GeneratedLine {
  std::string text;          // one feed line without '\n' (§5.1)
  RejectReason expected;     // None for a valid line, else the rule it breaks (Q6)
};

class QuoteGenerator {                      // no I/O, no threads, deterministic for a seed
public:
  static constexpr std::size_t kInvalidCount = 8;
  static constexpr const char* kSpoofSource = "SPOOF";   // used by the V-3 invalid line

  /// Throws std::invalid_argument if instruments is empty, invalid_ratio is outside [0, 1],
  /// an id breaks V-2, or source is kSpoofSource.
  QuoteGenerator(std::string source, std::vector<std::string> instruments,
                 double invalid_ratio, std::uint64_t seed);
  GeneratedLine next(std::int64_t ts_ns);   // ts_ns comes from the caller, so tests are repeatable
  static double base_price(std::size_t index) noexcept;   // 1.00, 1.25, 1.50, ...
};
```
```
next(ts_ns):
  if uniform() < invalid_ratio: return invalid_[pick(8)]        # one of the fixed invalid lines
  k     = pick(instruments.size())
  base  = base_price(k)
  bid   = base + base × 0.0001 × u         # u uniform in [-1, 1): base ± 0.01%   (was 0.001, DD-29)
  offer = bid + base × 0.0003              # a fixed spread, over twice the offset (was 0.0001, DD-29)
  return "<source>,<instrument k>,<bid>,<offer>,<ts_ns>", None
```
- **Prices (changed in review, DD-22; changed again in review, DD-29):** the base price plus or minus a random offset of ~~up to 0.1%, with a fixed spread~~ up to 0.01%, with a fixed spread of 0.03%. There is no state between lines, and every source quotes near the same base. ~~so the aggregated book is realistic and is sometimes crossed across sources (which exercises the flag).~~ The spread is more than twice the offset, so one source's bid is never above another's offer and the aggregated book is never crossed; the flag is tested by the unit tests that build crossed books. **Added after submission (DD-30):** with `crossed_pct` > 0, a valid line is, with that chance in %, centred at base × 1.0006 (`cross_above`) or base × 0.9991 instead of the base, so its bid is above every normal offer or its offer below every normal bid; the extra random number is drawn only when `crossed_pct` > 0, so the default stream is unchanged (§10). ~~A random walk with mean reversion per instrument.~~ Prices are written with `std::to_chars` (fixed, 6 decimals), which is locale-independent like the parser.
- **Invalid lines (changed in review, DD-22):** a fixed array of eight lines, one chosen at random. `{src}` is replaced by the generator's source id when it is constructed, so each line breaks exactly the rule it is tagged with (V-2 is checked before V-3, and V-3 before V-4):

  | Line | Rule |
  |---|---|
  | `{src},EURUSD,1.1,1.2` | V-1: a field is missing |
  | `{src},EURUSD,abc,1.2,1` | V-1: not a number |
  | `{src},EURUSD,1.1,1.2,1,extra` | V-1: too many fields |
  | `{src},EUR/USD,1.1,1.2,1` | V-2: bad id character |
  | `SPOOF,EURUSD,1.1,1.2,1` | V-3: another source's id |
  | `{src},EURUSD,-1.1,1.2,1` | V-4: negative bid |
  | `{src},EURUSD,1.3,1.2,1` | V-5: bid above offer |
  | `{src},EURUSD,1.1,1.2,0` | V-6: timestamp 0 |

  Lines over 256 bytes are not generated; the M2 parser tests cover that limit.
- **Different streams:** source *i* uses `seed + i`, so one `--seed` gives every source a different, repeatable stream.
- **Random numbers:** `std::mt19937_64`, whose output the standard fixes, and doubles in [0, 1) made by hand from its top 53 bits. The standard distributions are not specified exactly, so libstdc++ and libc++ would give different lines for the same seed (Q5).

#### 6.4.2 `queue`: `BoundedMpscQueue::push_for` (Q1)

```cpp
enum class PushStatus { kPushed, kTimeout, kClosed };
PushStatus push_for(T&& item, std::chrono::nanoseconds timeout);   // item moved from ONLY on kPushed
```
```
push_for(item, timeout):                 # push() and push_for() share one push_impl, like pop
  deadline = steady_clock::now() + timeout
  lock
  if full and not closed_:
    ++waiting_producers_
    not_full_.wait_until(lock, deadline, until: not full or closed_)
    --waiting_producers_
  if closed_: return kClosed
  if full:    return kTimeout            # item untouched; the caller still owns it
  items_.push_back(move(item)); unlock; not_empty_.notify_one(); return kPushed
```
`waiting_producers()` also counts producers waiting in `push_for`, so the tests can see a feed handler blocked on a full queue.

#### 6.4.3 `engine`: `FeedHandler`

```cpp
struct FeedConfig {
  std::string source_id;                    // V-3: every line must carry this id
  std::vector<std::string> instruments;
  double invalid_ratio = 0.0;
  std::uint64_t seed = 42;                  // the application gives source i the seed seed + i
  std::uint64_t max_lines = 0;              // finish after this many lines; 0 = until stopped (Q4)
  std::uint32_t lines_per_second = 0;       // added in M7 (DD-23 Q7): sleep 1 s / rate per line; 0 = unpaced
  std::chrono::milliseconds poll_interval{100};   // longest push_for wait before the stop flag is seen
};

enum class FeedState : std::uint8_t { kIdle, kRunning, kFinished, kStopped };

class FeedHandler {
public:
  /// Throws std::invalid_argument for a bad config (see QuoteGenerator).
  /// `out` and `stats` must outlive the handler (§4, Ownership).
  FeedHandler(FeedConfig config, BoundedMpscQueue<Quote>& out, Stats& stats);
  ~FeedHandler();                       // calls stop()
  // Not copyable, not movable: the thread uses `this`.

  void start();                         // std::logic_error if already started
  void request_stop() noexcept;         // sets the flag and returns at once (Q2)
  void stop();                          // request_stop(), then join; idempotent; no-op if never started

  FeedState state() const noexcept;     // kFinished: max_lines reached (observability, tests)
  std::uint64_t lines_generated() const noexcept;
  const std::string& source_id() const noexcept;

private:
  void run();
  bool handle_line(const std::string& text);
  bool push_until_stopped(Quote&& quote);
  FeedConfig config_;
  QuoteGenerator generator_;            // used only by the thread once started
  BoundedMpscQueue<Quote>& out_;
  Stats& stats_;
  std::atomic<bool> stop_{false};
  std::atomic<FeedState> state_{FeedState::kIdle};
  std::atomic<std::uint64_t> lines_{0};
  bool started_ = false;
  std::thread thread_;                  // last member
};
```

```
run():                                            # feed-handler thread
  state_ = kRunning
  while not stop_ and (max_lines == 0 or lines < max_lines):
    last_ts = max(system_clock now in ns, last_ts + 1)   # strictly increasing per source
    keep_going = handle_line(generator_.next(last_ts).text)   # the tag is only for the tests
    lines_ = ++lines
    if not keep_going: break                     # stopping while the queue was full
    if rate > 0: sleep_for(1 s / rate)           # added in M7 (DD-23 Q7)
  state_ = stop_ ? kStopped : kFinished

handle_line(text):                                # Stats updated per line (changed in review)
  q = parse_quote_line(text)                      # V-1
  if not q: rejected[Format].add(); return true
  reason = validate(*q, config_.source_id)        # V-2..V-6
  if reason != None: rejected[reason].add(); return true
  q->recv_ns = steady_clock now in ns             # "received" = decoded by the handler (Q7)
  if not push_until_stopped(move(*q)): return false
  accepted.add(); return true

push_until_stopped(quote):                        # waits while the queue is full (backpressure)
  loop:
    switch out_.push_for(move(quote), config_.poll_interval):
      kPushed:  return true
      kClosed:  request_stop(); return false      # closed under us: nothing more to do
      kTimeout: if stop_: return false            # the quote was never accepted: dropped (Q1)
```
~~**No pacing (changed in review, DD-22):** a source generates as fast as the ingest queue takes its lines, so the queue is usually full and the sources run at the aggregator's speed. A fixed rate can be added later with one sleep per line.~~ **Changed in review (M7, DD-23 Q7):** with `lines_per_second` > 0 the handler sleeps `1 s / rate` after each line (so the real rate is a little lower), so that `nc` subscribers keep up. 0 keeps the unpaced behaviour. A stop request is seen after the current sleep, within `1 s / rate`.

Why it is correct:
- **Backpressure (§6):** while `push_until_stopped` waits, the source generates nothing, so a full ingest queue slows every source down to the aggregator's speed. No accepted update is dropped while running.
- **Stop is seen within about one `poll_interval`:** between lines, and in the `push_for` slices while the queue is full. `Application` (M8) calls `request_stop()` on every handler and then `stop()` on each, so shutdown takes about one interval in total, not one per source (Q2).
- **A full queue at shutdown (§7):** the handlers are stopped and joined *before* the ingest queue is closed, and the aggregator is still running, popping batches. A handler blocked on a full queue therefore gets its push through within one aggregator batch; that quote is accepted and will be aggregated, and the handler sees the flag right after. `push_for` matters only when nothing drains the queue (a test with no consumer, or `Application` unwinding after an error): then the push times out and the handler drops that quote. It was never accepted into the queue, so FR-14 ("every update already accepted is aggregated") still holds.
- **Sources are independent:** each handler has its own thread and generator. They share only the queue (mutex) and `Stats` (atomics).
- **Shared state:** `stop_`, `state_` and `lines_` are atomics, read by other threads only for observability. No data is published through them. The generator is used only by the thread once it has started; `start()` happens-before everything the thread does.
- **Line accounting:** `lines_generated()` = `accepted` + Σ`rejected`, apart from at most one quote dropped at stop. The tests use this.
- **An exception escaping `run()`** ends the process through `std::terminate`, as for the aggregator (DD-21 Q8). Nothing in the loop reports errors by exception, so this means out of memory.

#### 6.4.4 Changes to other sections (applied after approval)

| Where | Change |
|---|---|
| FR-1 | Changed in review: N configurable **simulated** sources, each with a source id and its own seeded stream; one feed-handler thread each. |
| FR-3 | Removed in review: there are no connections to retry. |
| FR-4 | Unchanged: validation before enqueueing. |
| §1 diagram and text, §8 diagram | The feed sources are generators inside the feed-handler threads, not a separate process over TCP. |
| §4 | FeedHandler row: owns its generator; blocks in `push_for` while the queue is full; exits on the stop flag or at `max_lines`. The simulator process row is removed. |
| §5.1 | Stays as the **line format** the generator writes and the handler parses, including the 256-byte limit. The "`nc localhost 7001`" note is removed. |
| §7 diagram | "set stop flag, shutdown(fd)" becomes "`request_stop()` on every handler". |
| §9, §10 | `FeedSimulator` and `mda_feed_sim` are removed. `mda_aggregator` takes `--sources SRC_A,SRC_B,SRC_C --instruments … --invalid-ratio … --seed …` (parsed in M8). The publisher options stay until M7 decides. |
| Roadmap | M6 becomes "simulated sources and feed handler". The M8 end-to-end test runs the application alone (no simulator process). The demo commands change to match. |

#### 6.4.5 Open questions (decided in review: DD-22)

All recommendations were accepted (#63). Q3 was changed afterwards, when the generator was simplified (#64–#65).

| # | Question | Options | Recommendation |
|---|---|---|---|
| Q1 | How does `stop()` end a push blocked on a full ingest queue? | (a) add `push_for` (timed push) to `BoundedMpscQueue`; the handler retries in `poll_interval` slices and gives up only when stop is requested; (b) keep the blocking `push` and rely on §7: the aggregator is still draining, so the push completes; (c) `stop()` closes the ingest queue | **(a).** Under §7, (a) and (b) behave the same: the push completes. (a) also guarantees that `stop()` and the destructor return when nothing drains the queue (a test with no consumer, or `Application` unwinding after an error), where (b) hangs. (c) would break the other handlers' pushes and take the queue's close away from the shutdown order. Cost: one function in the M4 queue (a change to DD-20's interface) and four queue tests. |
| Q2 | How does `stop()` reach the thread? | (a) an atomic flag checked between lines and in every wait, plus `request_stop()` so all handlers are signalled before any is joined; (b) only `stop()` (flag and join, one handler at a time) | **(a).** With (b), stopping N handlers that are blocked on a full queue takes up to N × 100 ms. `request_stop()` is one line. |
| Q3 | Pacing | (a) 1 ms ticks: lines owed since the start are made in a burst each tick, at most 512 per tick; no catch-up after a backpressure wait; rate 0 = no pacing (your answer in #61); (b) one sleep per line | ~~**(a).**~~ **Changed in review (#65): no pacing for now.** Sources run as fast as the queue takes their lines. |
| Q4 | `max_lines` in `FeedConfig` | (a) add it: the handler finishes after N lines (`kFinished`); (b) leave it out: the handler always runs until stopped | **(a).** Tests can then check exact counts against a generator with the same seed, without stopping at a random point. M8's end-to-end test can use it to compare the final view with the expected one. |
| Q5 | Random numbers | (a) `mt19937_64` plus our own bits-to-double mapping; (b) `std::uniform_real_distribution` | **(a).** The engine is specified exactly; the distributions are not, so (b) would give different streams for the same seed under GCC and Clang (libc++). |
| Q6 | Does the generator know the validation rules? | (a) each line carries the `RejectReason` it should get, so `sim` depends on `core`; (b) the generator only writes text | **(a).** The tests can check every generated line against `parse_quote_line` and `validate`, so a wrong invalid line is caught, and the feed-handler tests can compare `Stats::ingest` with the tags exactly. The generator writes quotes, so it is domain code and may depend on `core`. |
| Q7 | Which clock stamps `recv_ns`, and when | (a) `steady_clock`, per line, after validation (the moment the handler has a valid quote: the equivalent of "received and decoded"); (b) `system_clock` | **(a).** `recv_ns` is for latency inside the process (feed handler → publisher, §11), which needs a clock that never jumps. Comparing with the source's `ts_ns` (from `system_clock`, like an exchange's event time) would need (b); it is not a requirement. |
| Q8 | Where does the generator live? | (a) `sim`, a separate area and library with no threads and no I/O; (b) `core` | **(a).** The core holds the production rules. Keeping synthetic data in its own area means a real feed replaces one library and one member of `FeedHandler` (the line source) without touching `core`. |

#### 6.4.6 Tests (`mda_tests`; no sockets)

**How the threaded tests avoid sleeps:** they wait on observable states with `spin_until_for` (10 s deadline that fails the test instead of hanging it): `state() == kFinished`, `waiting_producers()` or `lines_generated()`. Counters are read after `stop()` (the join gives happens-before), because a relaxed counter is not a synchronisation channel (M5 learning). To show that `stop()` returns promptly with no consumer on a full queue, `stop()` runs on a helper thread and must return within the deadline. No test asserts a tight time. **One test sleeps**, and not for correctness: see `BlockedQuoteSurvivesPushTimeouts`.

`QuoteGenerator` (`tests/unit/sim/quote_generator_test.cpp`):
- `SameSeedSameLines` (2 000 lines, same timestamps), `DifferentSeedsDifferentStreams`.
- `EveryLineMatchesItsTag`: 100 000 lines at ratio 0.2; each line through `parse_quote_line` and `validate` gives exactly its tag.
- `EveryInvalidLineOccurs`: at ratio 1, all eight lines and all six rules appear, and no line is valid.
- `ValidPricesAreBasePlusOrMinusOffset`: 100 000 lines, each uncrossed and within ~~0.1%~~ 0.01% of its base price (DD-29). `SourcesNeverCrossEachOther` (DD-29): three sources × 100 000 lines; per instrument, the highest bid is below the lowest offer. `DifferentSeedsDifferentStreams` allows up to 5 equal lines in 200, since the narrower offset leaves about 200 bids per instrument on the 6-decimal grid.
- Added after submission (DD-30): `CrossedPctTest` (table: 0, 1, 10 below, 50, 100 below; 100 000 lines): the share of lines away from the market is within ±0.005 of N%. `CrossingLinesMatchTheirTags` (N = 50, above and below, ratio 0.2). `CrossingQuotesCrossEveryOtherKind`: over 100 000 lines each, a crossing bid above is over every normal offer and every crossing offer below, and a crossing offer below is under every normal bid. `CrossedPctAboveHundredThrows`. CLI rows `CrossedPct*` (accept 0, 37, 100; reject 101, -1, 1.5, `abc`, empty). `BookLog.CrossedPctControlsCrossedBooks` (real runs at 0, 30 and 100: every line's best correct, crossed lines exactly when N > 0). Mutation check: 5 mutations (one crossing direction for every source, half the chance, too small a shift, 100 rejected, option not passed to the feeds), all caught.
- `InvalidRatioTest` (table: 0, 0.01, 0.1, 0.5, 1; 100 000 lines): the invalid fraction is within ±0.005, over 5 standard deviations at 0.1, so the check finds bias and cannot fail by chance.
- `QuoteGeneratorConstructorTest` (table): no instruments; ratio below 0, above 1, NaN; bad or empty source id; bad instrument id; the reserved `SPOOF` source id. `NonPositiveTimestampThrows`.

`BoundedMpscQueue::push_for` (`tests/unit/queue/bounded_mpsc_queue_test.cpp`): `OnFullTimesOutAndKeepsItem` (zero timeout: `kTimeout`, and a long string item is not moved from); `PushesAtOnceWhenThereIsSpace`; `BlocksUntilPop` (60 s timeout; `waiting_producers() == 1`, then a pop gives `kPushed`); `WokenByCloseKeepsItem`; `AfterCloseReturnsClosed`.

`FeedHandler` (`tests/unit/engine/feed_handler_test.cpp`, real queue and thread):
- `CountsMatchGeneratorTags` (table: ratios 0, 0.3, 1): `max_lines` 10 000, queue capacity 16 384, so no consumer is needed. After `kFinished` and `stop()`: `accepted` and every `rejected[r]` equal the counts of the tags from a second generator with the same seed, and the queue holds exactly the valid lines, in order, with matching fields (`ts_ns` aside). This covers each rule, V-3 spoofing included, through the real handler.
- `RecvNsStampedAndTimestampsIncrease`: every quote's `recv_ns` lies between a `steady_clock` read before `start()` and one after `stop()`; `ts_ns` strictly increases.
- `SeveralSourcesKeepTheirOrder`: three handlers with seeds 1, 2, 3 on one queue, `max_lines` 5 000 each; each source's quotes arrive complete and in order, and `accepted` sums over the three.
- `BackpressureBlocksSourceUntilDrained`: capacity 4, `max_lines` 1 000, `poll_interval` 1 ms. The handler blocks (`waiting_producers() == 1`, `lines_generated()` below 1 000); the test then drains until `kFinished` and gets all 1 000 quotes in order.
- `BlockedQuoteSurvivesPushTimeouts`: capacity 1, `poll_interval` 1 ms, `max_lines` 2. The second quote waits through many `push_for` timeouts and must still arrive. It is the suite's one sleep (50 ms): a correct handler passes whatever its length, even zero; the sleep only gives a handler that drops on timeout time to show it (added after the mutation run).
- `StopWhileBlockedOnFullQueue`: capacity 1, no consumer. After `waiting_producers() == 1`, `stop()` returns. The queue holds one quote, `accepted` = 1, and the blocked quote was dropped (Q1).
- `ShutdownOrderDeliversBlockedQuote` (§7): as above, but a helper thread calls `stop()` while the test pops. After `stop()` returns, the quotes popped plus those left in the queue equal `accepted` exactly: nothing accepted is lost.
- `StopWhileRunningFlatOut`: no limit, a consumer thread draining; `stop()` returns.
- `ClosedQueueStopsHandler`: a queue closed under the handler ends it (`kStopped`).
- `FeedHandlerLifecycle`: `stop()` without `start()`; `stop()` twice; destructor while running; `start()` twice throws; the constructor rejects a bad source id.

All of these run under the `debug`, `asan` and `tsan` presets. **Mutation check** (temporary, not committed, run on the simplified code), and what caught each mutation:

| Mutation | Caught by |
|---|---|
| No V-3 check (validate against the quote's own source) | `CountsMatchGeneratorTags/MostlyValid`, `/AllInvalid`, `SeveralSourcesKeepTheirOrder` |
| Blocking `push` instead of `push_for` | `StopWhileBlockedOnFullQueue`, `DestructorWhileRunningJoins` (timeouts) |
| Drop the quote on any `push_for` timeout | `BlockedQuoteSurvivesPushTimeouts` (added: every other test drains faster than the timeout) |
| `accepted` not counted | seven tests, e.g. `SeveralSourcesKeepTheirOrder`, `BackpressureBlocksSourceUntilDrained` |
| V-1 rejections not counted | `CountsMatchGeneratorTags/MostlyValid`, `/AllInvalid` |
| `recv_ns` not stamped | `RecvNsStampedAndTimestampsIncrease`, `BackpressureBlocksSourceUntilDrained` |
| Closed queue does not stop the handler | `ClosedQueueStopsHandler` |
| State always `kFinished` | `StopWhileBlockedOnFullQueue`, `StopWhileRunningFlatOut`, `ClosedQueueStopsHandler`, and others |
| Spoof line tagged valid | `EveryLineMatchesItsTag`, `EveryInvalidLineOccurs`, `SeveralSourcesKeepTheirOrder`, and others |
| `{src}` replaced by a wrong id | `EveryLineMatchesItsTag`, `CountsMatchGeneratorTags` |
| Offset of 1% instead of 0.1% | `ValidPricesAreBasePlusOrMinusOffset` |
| Offer below bid | twelve tests, generator and handler |
| Timestamps not forced to increase (plain `system_clock`) | **Not caught.** The guard is for a system clock that steps back, which a test cannot cause without an injected clock. |

**Implementation notes** (flagged for review): the handler parses into an `std::optional` and checks it before validating, so clang-tidy can follow the optional access. The `push_for` retry has a `NOLINTNEXTLINE(bugprone-use-after-move)` with its reason: `push_for` moves only on success.


### 6.5 Publisher design (M7, decided in review: DD-23)

M7 connects the publish ring (`SpscRing<BestQuoteUpdate>`, M4), which the aggregator fills and closes (M5), to TCP clients. The design and every recommendation in §6.5.5 were approved unchanged (#76); Q7 was answered by adding a rate to the feed handlers now. **Decided in review (#71–#74, DD-23):** keep the TCP publisher of FR-9, FR-11 and FR-16, written in its simplest form. Two alternatives were considered and not chosen: an in-process publisher (a latest-view cache with `snapshot()` and a bounded queue per subscriber), and the full specification with an output buffer per client.

**The main simplification: no output buffer per client.** Every line goes out with one non-blocking `send(MSG_DONTWAIT | MSG_NOSIGNAL)`. A send that would block, or that sends only part of the line, means the client is slow, so it is disconnected at once. The kernel's socket send buffer is the slow-client limit, which replaces FR-11's 1 MiB buffer (changed in review). That removes the buffer, the partial-write bookkeeping and `POLLOUT` handling.

| Class / function | Area | Threads | Role |
|---|---|---|---|
| `parse_command`, `format_bbo` | `core` (`protocol.hpp/.cpp`) | none, no I/O | The §5.2 protocol as pure functions: one command line in, one `BBO` line out |
| `is_valid_id` | `core` (`validation.hpp`) | none | The V-2 id rule, now public, so commands use the same rule as the feed (Q3) |
| `Fd` | `net` (`fd.hpp`, header-only) | none | RAII owner of one file descriptor; move-only |
| `listen_tcp`, `accept_client`, `local_port`, `send_line` | `net` (`tcp.hpp/.cpp`) | none | Thin POSIX wrappers. They know nothing about quotes |
| `Publisher` | `engine` (`publisher.hpp/.cpp`) | 1 | Owns the listening socket, the clients and the latest-view cache. One `poll` loop: accept, read commands, drain the ring |

**Dependencies:** `net` → nothing in `mda`. `engine` → `core`, `queue`, `net`. `core` stays free of I/O (NFR-6): the protocol is text in, text out.
**CMake:** `mda_core` adds `core/protocol.cpp`. A new static library `mda_net` (`net/tcp.cpp`) has no dependency on `mda_core`. `mda_engine` adds `engine/publisher.cpp` and links `mda_net`. Tests stay in `mda_tests` and use loopback sockets on port 0.

#### 6.5.1 `core`: the protocol

```cpp
struct Command {
  enum class Kind : std::uint8_t { kSnapshot, kSubscribe, kEmpty, kBad };
  Kind kind = Kind::kBad;
  std::string instrument;              // set for kSnapshot and kSubscribe
};

/// One line without its '\n'. A single trailing '\r' is ignored (nc, telnet). "SNAPSHOT <id>" or
/// "SUBSCRIBE <id>": upper case, one space, an id that passes V-2. An empty line is kEmpty,
/// anything else kBad (Q2, Q3).
Command parse_command(std::string_view line);

/// "BBO,<seq>,<instrument>,<bid>,<bid_src>,<offer>,<offer_src>,<crossed 0|1>,<ts_ns>\n" (§5.2).
/// Prices are written with std::to_chars (shortest form that reads back as the same double,
/// locale-independent, like the parser).
std::string format_bbo(const BestQuoteUpdate& update);

bool is_valid_id(std::string_view id) noexcept;   // V-2, moved out of validate() (Q3)
```

#### 6.5.2 `net`: RAII descriptor and TCP helpers

```cpp
class Fd {                                    // owns one descriptor; close() in the destructor
public:
  Fd() noexcept = default;                    // empty: get() == -1
  explicit Fd(int fd) noexcept;
  Fd(Fd&&) noexcept; Fd& operator=(Fd&&) noexcept;   // the source is left empty
  Fd(const Fd&) = delete; Fd& operator=(const Fd&) = delete;
  ~Fd();
  int get() const noexcept;
  explicit operator bool() const noexcept;    // get() >= 0
};

/// A non-blocking socket listening on 127.0.0.1:port (port 0 = any free port), SO_REUSEADDR.
/// Throws std::system_error (bad port, port in use), so the application fails fast (FR-15).
Fd listen_tcp(std::uint16_t port);
std::uint16_t local_port(const Fd& socket);   // the port actually bound (tests use port 0)
/// Accepts one pending connection as a non-blocking socket; an empty Fd if none is pending.
Fd accept_client(const Fd& listener);
/// One send(MSG_DONTWAIT | MSG_NOSIGNAL). True only if the whole line was sent. False if it
/// would block, was partial, or the peer has gone (EPIPE, ECONNRESET): no SIGPIPE either way.
bool send_line(const Fd& socket, std::string_view line);
```

#### 6.5.3 `engine`: `Publisher`

```cpp
class Publisher {
public:
  static constexpr std::chrono::milliseconds kPollInterval{1};    // §4
  static constexpr std::size_t kMaxCommandLength = 64;             // "SUBSCRIBE " + 32-char id fits

  /// Opens the listening socket now, so a bad or busy port fails before any thread starts (FR-15).
  /// `in` and `stats` must outlive the publisher (§4, Ownership).
  Publisher(SpscRing<BestQuoteUpdate>& in, Stats& stats, std::uint16_t port);
  ~Publisher();                         // calls stop()
  // Not copyable, not movable: the thread uses `this`.

  void start();                         // std::logic_error if already started
  void stop();                          // see Q1; idempotent; no-op if never started
  std::uint16_t port() const noexcept;  // the bound port (useful with port 0)

private:
  struct Client {
    Fd fd;
    std::string input;                  // bytes received, not yet a whole line
    std::set<std::string> subscriptions;
  };
  void run();
  void accept_new();
  bool read_commands(Client& client);   // false: drop the client
  bool handle(Client& client, const Command& command);
  std::size_t drain_ring();             // returns how many updates were popped

  SpscRing<BestQuoteUpdate>& in_;
  Stats& stats_;
  Fd listener_;
  std::uint16_t port_;
  std::vector<Client> clients_;                          // thread only, once started
  std::unordered_map<std::string, std::string> latest_;  // instrument -> its last BBO line (Q5)
  std::atomic<bool> stop_{false};
  bool started_ = false;
  std::thread thread_;                  // last member
};
```

```
run():                                            # publisher thread
  loop:
    poll(listener_ + every client fd, POLLIN, kPollInterval)
    for each client with POLLIN (or POLLHUP/POLLERR):
      if not read_commands(client): mark dropped
    if listener_ readable: accept_new()           # all pending; stats.clients++ each
                                                  # (after the reads: pollfds match clients_ by index)
    s = stop_.load(acquire)                       # Q1: read before closed()
    c = in_.closed()                              # §6.2.2: read closed() BEFORE the last drain
    n = drain_ring()
    remove dropped clients                        # read or send failures; their Fd closes (RAII)
    if c ? n == 0 : s: break                      # closed and drained, or abandoned (Q1)
  clients_.clear()                                # every client Fd closes (RAII): clients see EOF
                                                  # listener_ closes in ~Publisher

read_commands(client):
  r = recv(client.fd, 4 KiB buffer)
  if r == 0 or (r < 0 and errno not EAGAIN/EINTR): return false          # peer has gone
  client.input += bytes
  for each complete line in client.input (up to '\n'):
    if not handle(client, parse_command(line)): return false
  keep the unfinished tail in client.input
  if client.input.size() > kMaxCommandLength: return false               # Q2: no '\n' in sight
  return true

handle(client, cmd):                              # every reply goes through send_line
  kEmpty:     return true                         # Q2
  kBad:       return send_line("ERR bad command\n")
  kSnapshot:  return send_line(latest_[i] if known, else "ERR unknown <i>\n")   # FR-16
  kSubscribe: client.subscriptions.insert(i)                             # a set: twice is harmless (Q4)
              return send_line("OK SUBSCRIBE <i>\n") and (i unknown or send_line(latest_[i]))   # FR-11

drain_ring():
  n = 0
  while in_.try_pop(u):
    line = format_bbo(u); latest_[u.instrument] = line; ++n
    for each client subscribed to u.instrument:   # a scan of clients_ (Q6)
      if not send_line(client.fd, line):
        mark dropped; stats.slow_clients++        # NFR-4, FR-11: disconnected, never waited for
  stats.received += n
  return n

stop():                                           # main thread (or the destructor)
  if not thread_.joinable(): return
  stop_.store(true, release); thread_.join()
```

Why it is correct:
- **The aggregator is never slowed (NFR-4):** the only thing the aggregator shares with the publisher is the ring. The publisher never waits on a client: every socket call is non-blocking, and a client that cannot take a line is dropped. If the publisher itself fell behind, the ring would fill and the aggregator would conflate (§6.1), not block.
- **One slow client does not slow the others:** sends are non-blocking, so a slow client costs one failed `send` before it is dropped.
- **Image, then stream, in `seq` order:** one thread does everything. A `SUBSCRIBE` is handled between two ring drains, so the client gets `OK`, the image (the last update drained), then every later update for that instrument in ring order. The ring keeps the aggregator's order (§6.1), so `seq` increases, with gaps only from conflation.
- **Shutdown drains everything (§7):** `closed()` is read before the drain that must come back empty (§6.2.2), so every update pushed before `close()` is sent to its subscribers before the thread ends. Then every socket closes (RAII), and clients see EOF.
- **`stop()` cannot lose updates in the §7 order (Q1):** main calls `publisher.stop()` after `aggregator.stop()` has returned, so `close()` happened-before `stop_ = true`. A loop pass that sees `s == true` therefore also sees `c == true`, and keeps draining until a drain comes back empty. `s` only ends the loop when the ring was never closed (a test, or unwinding after an error).
- **No SIGPIPE:** `MSG_NOSIGNAL` on every send. A client that has gone is noticed on its next `recv` (0) or `send` (`EPIPE`).
- **Shared state:** the sockets, `clients_` and `latest_` are used only by the publisher thread once it starts. `start()` happens-before the thread. `port_` is set in the constructor. `stop_` is atomic. `Stats` as in §6.3.1.
- **A slow client's last line may be cut short:** a partial send leaves part of a line on the wire before the close. The client sees a truncated line, then EOF. That is acceptable for a client we are disconnecting.

**`Stats::publication`** gets two counters: `slow_clients` (disconnected because a send would block) and `received` (updates popped from the ring). After shutdown, `received == aggregation.published`: M8's end-to-end test can check that nothing was lost between aggregator and publisher.

#### 6.5.4 Changes to other sections

Applied with this draft, because they follow from the decision itself (#74):

| Where | Change |
|---|---|
| FR-9 | Listens on **127.0.0.1** (changed in review; was any interface, which §12 already ruled out). |
| FR-11 | Slow subscriber: ~~output buffer over its limit (default 1 MiB)~~ **a send that would block or is partial** (the kernel's send buffer is the limit). Changed in review. |
| FR-13 | Counters add slow-client disconnects. |
| §4 Publisher row | Owns the listening socket, client sockets, input buffers and the latest-view cache; **no output buffers**. Exits when the ring is closed and drained. |
| §7 diagram | "flush client buffers, close sockets" becomes "close sockets" (nothing is buffered). |
| §8 diagram | "append to buffers of subscribers, send()" becomes "send() to each subscriber; would block → disconnect". |
| §12 | A slow client's last line may be cut short; one `send` per line per subscriber (batching per client is the throughput upgrade). |
| Roadmap M7 | Deliverables as in this section. |

Applied after approval (#76): §5.2 (CR, empty lines, line limit, id rule in commands, repeated `SUBSCRIBE`); §6.4.3 and §10 (the feed-handler rate, Q7).

#### 6.5.5 Open questions (decided in review: all recommendations accepted, Q7 changed, #76)

| # | Question | Options | Recommendation |
|---|---|---|---|
| Q1 | How does `stop()` end the thread? | (a) the loop ends by itself when the ring is closed and drained. `stop()` also sets a flag, which ends the loop only if the ring is not closed (`c ? n == 0 : s`); (b) `stop()` only joins, and the loop ends only on closed and drained | **(a).** In the §7 order both behave the same: everything is drained. (b) hangs `stop()` and the destructor whenever the ring is never closed (a test without an aggregator, or `Application` unwinding after an error). It is the same reason as `push_for` in DD-22 Q1. |
| Q2 | Odd input lines | (a) strip one trailing `\r`; ignore empty lines; a client that sends more than 64 bytes without `\n` is disconnected; (b) treat all of them as `ERR bad command` and keep reading | **(a).** `nc` sends a blank line when you press Enter twice, and telnet ends lines with `\r\n`, so both would get errors under (b). A 64-byte line cannot be a valid command, and discarding up to the next `\n` would need resynchronisation code. |
| Q3 | Which instrument ids does a command accept? | (a) the V-2 rule, through a new public `is_valid_id()` that `validate()` also uses; (b) any non-empty word | **(a).** The same rule on both sides. `SUBSCRIBE EUR/USD` gets `ERR bad command` instead of a subscription that can never receive data. Commands are case-sensitive, with exactly one space, as §5.2 writes them. |
| Q4 | `SUBSCRIBE` twice to the same instrument | (a) idempotent: `OK` and the image again, but one stream (subscriptions are a set); (b) `ERR already subscribed` | **(a).** No new reply in the protocol, and a client can use it to get the image again. |
| Q5 | What does the latest-view cache hold? | (a) the formatted `BBO` line per instrument; (b) the `BestQuoteUpdate` | **(a).** The cache is used only to send that line (`SNAPSHOT`, the image after `SUBSCRIBE`). Each update is formatted once and the same string is sent to every subscriber. |
| Q6 | Finding an instrument's subscribers | (a) scan every client's set for each update; (b) an index `instrument → clients` | **(a).** A handful of clients in this application; (b) must be kept in step when clients go. It is the upgrade if there are many clients. |
| Q7 | Demo with unpaced sources (DD-22) | (a) decide in M8: the sources generate as fast as the aggregator takes them, so an `nc` printing to a terminal is likely to be disconnected as slow; a per-source rate (one sleep per line) would fix it; (b) do something in M7 | ~~**(a).**~~ **Changed in review (#76): (b), done in M7.** `FeedConfig::lines_per_second` (0 = unpaced): the feed handler sleeps `1 s / rate` after each line, "so nc clients can survive". The publisher's behaviour is unchanged: a client that cannot keep up is still cut off. |

#### 6.5.6 Tests (`mda_tests`, loopback sockets on port 0)

**How the tests avoid sleeps.** The test thread is the ring's producer, and the publisher runs its real thread on port 0. A small blocking test client (`tests/unit/test_client.hpp`) connects and has `send_line`, `read_line` and `wait_closed`, all of which `poll` with a 10 s deadline that fails the test instead of hanging it. Ordering comes from the protocol, not from timing:
- After `OK SUBSCRIBE X`, the subscription exists, so anything pushed after that reaches the client.
- Before a `SNAPSHOT`, the test spins until `stats.publication.received` reaches the number of updates pushed. The publisher updates the cache before it adds to the counter, and the same thread handles the `SNAPSHOT` afterwards, so the cache is up to date.

`core/protocol_test.cpp` (tables, named rows):
- `ParseCommandTest`: `Snapshot`, `Subscribe`, `TrailingCrIgnored`, `EmptyLine`, `CrOnlyIsEmpty`, `LowerCaseVerb`, `MissingInstrument`, `TwoSpaces`, `TrailingSpace`, `ExtraWord`, `UnknownVerb`, `BadIdCharacter`, `IdTooLong` (33), `IdAtLimit` (32).
- `FormatBboTest`: `Plain`, `Crossed`, `LargeSeqAndTimestamp`; plus `PricesReadBack` (format, then parse the prices back with `from_chars`: equal doubles).
- `IsValidIdTest` is covered by the existing V-2 rows in `validation_test.cpp`, which now go through `is_valid_id`.

`net/tcp_test.cpp`: `ListenOnPortZeroGivesAPort`; `PortInUseThrows`; `FdClosesOnDestruction` (`fcntl(F_GETFD)` then fails with `EBADF`); `FdMoveLeavesSourceEmpty`; `AcceptWithNothingPendingIsEmpty`; `SendLineToClosedPeerReturnsFalse` (no SIGPIPE: the test process would die).

`engine/publisher_test.cpp` (real ring, thread and sockets):
- `SnapshotTest` (table): `KnownInstrument` (the `BBO` line of the last update), `UnknownInstrument` (`ERR unknown USDJPY`), `LatestOfSeveralUpdates`, `ConnectionStaysOpen` (two snapshots on one connection).
- `SubscribeGivesImageThenOnlyItsUpdates`: EURUSD seq 1 pushed and received. `SUBSCRIBE EURUSD` gives `OK`, then the seq 1 image. Then GBPUSD 1, EURUSD 2, GBPUSD 2, EURUSD 3 are pushed, and the client reads exactly EURUSD 2, 3, in order, with no GBPUSD. Then a final `SNAPSHOT GBPUSD` on the same connection gets GBPUSD 2, which shows the connection still takes commands and that no GBPUSD line was in between.
- `SubscribeBeforeInstrumentExists`: `SUBSCRIBE USDJPY` gives only `OK`. The first update pushed afterwards is the next line.
- `SeveralClientsAndInstruments` (FR-9): A subscribes to EURUSD; B subscribes to EURUSD and GBPUSD on one connection. Each gets exactly its instruments, in order.
- `BadCommandKeepsConnection`: `HELLO` gives `ERR bad command`, then a valid `SNAPSHOT` works. The variants are in the parser table.
- `CommandsSplitAndJoined`: two commands in one `send` get two replies. Then `"SNAPSHOT GBPUSD\nSNAP"` in one send: its reply proves the publisher has read the whole chunk, including the unfinished `SNAP`, before `"SHOT EURUSD\n"` is sent, so the second read must complete the kept tail. *Changed during implementation:* the planned version (one command over two plain sends) passed even with the tail discarded, because the kernel merged the halves.
- `TooLongLineDisconnects`: 65 bytes without `\n` → EOF.
- `SlowClientDisconnectedOthersKeepReceiving` (FR-11, NFR-4): the slow client sets a 4 KiB `SO_RCVBUF` before connecting, subscribes to EURUSD and never reads. A fast client subscribes to EURUSD and reads on a helper thread. The test pushes updates until `slow_clients == 1` (10 s deadline), then a final marker update. The fast client gets every update in `seq` order with no gap, up to the marker. The slow client sees EOF (or a reset) after its buffered data.
- `ClientThatLeftIsDropped`: a subscriber closes its socket, then updates are pushed. The publisher does not die (no SIGPIPE), and the next client works.
- `ShutdownDrainsRingUntilClosed` (§6.2.2, §7): ring capacity 16, a subscriber. The test pushes 10 000 updates (retrying `try_push` while full), then calls `close()`. The publisher thread ends by itself (`stop()` then only joins). The client gets all 10 000 in order, then EOF. `received == 10 000`.
- `StopWithOpenRingReturns` (Q1): no `close()`, so `stop()` returns, and a connected client sees EOF.
- `PublisherLifecycle`: `stop()` without `start()`; `stop()` twice; the destructor while running; `start()` twice throws; a port in use throws from the constructor.

Added during implementation: `SnapshotTest` rows `NothingPublishedYet`, `CrLfLineEnding`, `EmptyLinesIgnored`; `SubscribeTwiceGivesOneStream` (Q4); `Tcp.SendLineDeliversWholeLine`; `FeedHandlerTest.RateSpacesLinesOut` (50 lines at 1000/s take at least 50 ms: `sleep_for` never returns early, so the lower bound holds on any machine, and no upper bound is checked).

**Two techniques the tests rely on:**
- **Fences.** A `SNAPSHOT` whose reply follows the expected stream shows that nothing else was sent in between, because the publisher answers on the same thread and in order. A fence is valid only after the publisher has drained the updates it should follow: the tests wait for `received` (`push_and_wait`) or read the last update first. The first version of two tests sent the fence straight after `try_push`, and the publisher answered it before draining. The tests were wrong, not the publisher.
- **Pacing the producer to a reader.** The shutdown and slow-client tests keep their reading client within 256 lines of the pushes, so its own buffers can never fill, however slowly its thread runs under TSAN. Only the deliberately slow client (a 4 KiB `SO_RCVBUF`, never reads) is cut off. The test client sets `TCP_NODELAY`, so split sends are not held back by Nagle's algorithm (this took one test from 43 ms to 1 ms).

All run under the `debug`, `asan` and `tsan` presets; the new tests also passed 100 repeated runs under debug and 30 under tsan. **Mutation check** (temporary, not committed), and what caught each mutation:

| Mutation | Caught by |
|---|---|
| `closed()` read after the drain | **Not caught** (300 runs of `ShutdownDrainsRingUntilClosed`). The race window is a few instructions; catching it needs a hook between the drain and the read. The rule is argued in §6.2.2 and tested at the ring level in M4. |
| Break on `closed()` without requiring an empty drain | **Not caught, and equivalent:** `closed()` is read before the drain, and `drain_ring()` pops until the ring is empty, so once `closed()` was true one drain gets everything. The `drained == 0` condition matters only for a consumer that drains in bounded batches. It is kept because it is the §6.2.2 rule as written. |
| Every client gets every update (subscriptions ignored) | `SubscribeGivesImageThenOnlyItsUpdates`, `SeveralClientsAndInstruments` |
| No image on `SUBSCRIBE` | `SubscribeGivesImageThenOnlyItsUpdates`, `SubscribeTwiceGivesOneStream` |
| A failed send does not drop the client | `SlowClientDisconnectedOthersKeepReceiving` |
| Blocking sends (no `MSG_DONTWAIT`, and accepted sockets blocking) | `SlowClientDisconnectedOthersKeepReceiving` (the publisher blocks on the slow client) |
| No `MSG_NOSIGNAL` | `Tcp.SendLineToClosedPeerReturnsFalseWithoutSigpipe` (the process dies of SIGPIPE) |
| The unfinished tail of the input is discarded | `CommandsSplitAndJoined` (after it was made deterministic), `TooLongLineDisconnects` |
| Cache not updated | ten tests, e.g. every `SnapshotTest` row with a known instrument |
| `stop()` ignores the flag | `StopWithOpenRingReturns`, the lifecycle tests and every test that destroys a running publisher (timeouts) |
| Too-long input not disconnected | `TooLongLineDisconnects` |
| Trailing `\r` not stripped | `ParseCommandTest/TrailingCrIgnored`, `/CrOnlyIsEmpty`, `SnapshotTest/CrLfLineEnding` |
| Empty line answered as bad | `ParseCommandTest/EmptyLine`, `/CrOnlyIsEmpty`, `SnapshotTest/EmptyLinesIgnored` |
| Crossed flag inverted | every `FormatBboTest` row |
| V-2 not applied to commands (any non-empty id) | `BadCommandKeepsConnection`, six `ParseCommandTest` rows |
| Rate sleep removed | `FeedHandlerTest.RateSpacesLinesOut` |
| `clients` counter not incremented | `SeveralClientsAndInstruments`, `StopWithOpenRingReturns` |

**Implementation notes** (flagged for review):
- In each loop pass the clients are read before new connections are accepted, so the `pollfd` array still matches `clients_` by index. A client accepted in a pass is first polled in the next one (1 ms later).
- `slow_clients` counts every client dropped because a send to it failed, which includes a client that has gone away without its EOF having been read yet (`EPIPE`). `ClientThatLeftIsDropped` therefore does not check the counter.
- `received` is not added to on empty drains (every 1 ms while idle).
- `send_line` takes a `const Fd&`; `listen_tcp` and `accept_client` use `SOCK_NONBLOCK | SOCK_CLOEXEC` (Linux-specific, §12). Three `reinterpret_cast`s to `sockaddr*` carry a `NOLINT` with the reason (the POSIX API).

### 6.6 Application wiring and shutdown (M8, decided in review: DD-24)

M8 connects the M4–M7 components into the `mda_aggregator` process: command line in, signals, start, the §7 shutdown, the final stats. Nothing new is concurrent: `Application` only calls `start()` and `stop()` on the existing threads in a fixed order.

| Class / function | Area | Threads | Role |
|---|---|---|---|
| `AppConfig`, `parse_args`, `usage` | `core` (`cli.hpp/.cpp`) | none, no I/O | Parses and validates the §10 options (FR-15). Pure: argv in, config or error message out |
| `format_stats` | `core` (`stats.hpp`, `stats.cpp`) | none, no I/O | The FR-13 printout as a string, one `name value` line per counter |
| `QuoteBook::current` | `core` (`quote_book.hpp`) | none | The image last emitted for the instrument (`std::optional<BestQuoteUpdate>`), so a test can compare what a subscriber saw with the final view (Q3) |
| `Application` | `engine` (`application.hpp/.cpp`) | starts 2 + N | Owns the queues, `Stats` and every component; `start()` downstream first; `stop()` in the §7 order |
| `main` | `apps/mda_aggregator.cpp` | main | Parse; block SIGINT/SIGTERM; build and start `Application`; `sigwait`; stop; print stats; exit code |

#### 6.6.1 Interfaces

```cpp
// core/cli.hpp
struct AppConfig {
  std::vector<std::string> sources;       // --sources A,B,C          required
  std::vector<std::string> instruments;   // --instruments X,Y        required
  double invalid_ratio = 0.01;            // --invalid-ratio          [0, 1]
  std::uint32_t crossed_pct = 0;          // --crossed-pct            0..100 (added after submission, DD-30)
  std::uint64_t seed = 42;                // --seed                   source i gets seed + i
  std::uint32_t rate = 0;                 // --rate                   lines/s per source, 0 = unpaced
  std::uint16_t port = 9000;              // --listen                 0..65535, 0 = any free port (Q2)
  std::size_t ingest_capacity = 65536;    // --ingest-capacity        >= 1
  std::size_t publish_capacity = 16384;   // --publish-capacity       power of two
  std::uint64_t max_lines = 0;            // --max-lines              per source, 0 = unlimited (tests)
};
struct CliResult {
  std::optional<AppConfig> config;        // set on success
  bool help = false;                      // --help: print usage, exit 0
  std::string error;                      // set on failure, e.g. "--listen: not a port: 9x"
};
CliResult parse_args(const std::vector<std::string_view>& args);  // args without argv[0]
std::string usage();

// core/stats.hpp
std::string format_stats(const Stats& stats);  // read after every writer is joined

// engine/application.hpp
class Application {
public:
  explicit Application(const AppConfig& config); // builds everything; starts no thread.
                                                 // Throws std::system_error (port busy) or
                                                 // std::invalid_argument (e.g. source "SPOOF")
  ~Application();                                // calls stop()
  // not copyable, not movable (the threads hold references to members)
  void start();                                  // publisher, aggregator, feed handlers
  void stop();                                   // §7 order; idempotent; no-op if never started
  std::uint16_t port() const noexcept;           // the bound port (port 0 in tests)
  const Stats& stats() const noexcept;           // final only after stop()
  const QuoteBooks& books() const noexcept;      // read only after stop()
  bool feeds_done() const noexcept;              // every handler reached max_lines (tests)
private:                                         // declaration order = construction order
  Stats stats_;
  BoundedMpscQueue<Quote> ingest_;
  SpscRing<BestQuoteUpdate> publish_;
  Publisher publisher_;                          // binds the port in its constructor (FR-15)
  Aggregator aggregator_;
  std::vector<std::unique_ptr<FeedHandler>> feeds_; // FeedHandler is not movable
};
```

Members are destroyed in reverse order, so even when a constructor or `start()` throws, the destructors run feeds → aggregator → publisher → queues: the §7 order.

#### 6.6.2 Pseudocode

```
main(argc, argv):
  r = parse_args(argv[1..])
  if r.help:   print usage() to stdout; return 0
  if r.error:  print "mda_aggregator: " + error + "\n" + usage() to stderr; return 2
  set = {SIGINT, SIGTERM}
  pthread_sigmask(SIG_BLOCK, set)                  # first, before any thread exists:
                                                   # every thread inherits the mask
  try:
    Application app(*r.config)                     # port bound, generators checked
    app.start()
    print "listening on 127.0.0.1:" + app.port()   # stdout, flushed: the readiness line
    sigwait(set, &sig)                             # the only place a signal is taken
    print "stopping on " + name(sig) to stderr
    app.stop()
    print format_stats(app.stats()) to stdout
    return 0
  catch std::exception e:                          # start-up failure (port busy, bad id)
    print "mda_aggregator: " + e.what() to stderr; return 1     # ~Application stops threads

Application::start():
  publisher_.start(); aggregator_.start()          # downstream first: no update waits
  for f in feeds_: f.start()                       # for a consumer that is not running

Application::stop():                               # §7
  for f in feeds_: f.request_stop()                # all signalled before any join (DD-22 Q2)
  for f in feeds_: f.stop()                        # join; a full-queue push gives up ≤ 100 ms
  aggregator_.stop()                               # close ingest, drain, flush pending,
                                                   # close the ring, join
  publisher_.stop()                                # ring closed: drain everything, close
                                                   # clients, join
```

Risks, one line each:
- **Signal before the mask:** the mask is the first thing `main` does after parsing, and parsing starts no thread. The mask mutation below checks it.
- **Signal to another thread:** impossible, every thread inherits the blocked mask; only `sigwait` in main takes SIGINT/SIGTERM.
- **Second Ctrl-C during shutdown:** stays blocked and pending, so it is ignored; shutdown is bounded (feed handler ≤ 100 ms or `1 s / rate`, then drains).
- **Process test sends SIGINT too early:** it waits for the readiness line, which is printed after the mask and `start()`.
- **A throw after some threads started:** `~Application` → `stop()`; each component's `stop()` is a no-op if it never started.
- **SIGPIPE:** the publisher sends with `MSG_NOSIGNAL` (M7); no other writes to sockets.
- **Lost quotes:** none accepted are lost, because feeds are joined before the ingest queue is closed (§7, M5/M6 proofs unchanged).

#### 6.6.3 Open questions (decided in review: all recommendations accepted, #83)

| # | Question | Options | Recommendation |
|---|---|---|---|
| Q1 | Where does the signal code live? | (a) in `main`, about 10 lines, covered by the process test; (b) an RAII `ShutdownSignals` class in `engine` that blocks in its constructor and restores the mask in its destructor | **(a).** Only one place blocks signals, and the process never needs the old mask back. |
| Q2 | `--listen 0` | (a) allowed: the kernel picks a free port, and `main` prints the bound port in its readiness line; (b) rejected as a bad port | **(a).** The process test needs it to avoid fixed ports, and the readiness line tells it when SIGINT is safe. |
| Q3 | How a test reads the final view | (a) `QuoteBook::current()` in `core` plus `Application::books()` after `stop()`; (b) a `SNAPSHOT` per instrument before stopping | **(a).** (b) races with the feeds still running, and after `stop()` there is no publisher to ask. |
| Q4 | Option syntax | (a) `--name value` only, each option at most once, unknown options and stray words are errors, lists are comma-separated with no empty or duplicate items, ids must pass V-2, numbers parse fully with `from_chars`; (b) also accept `--name=value` | **(a).** One form, simplest to table-test. |
| Q5 | Required options and defaults | (a) `--sources` and `--instruments` required; the rest default as in §10 (`--listen 9000`, `--invalid-ratio 0.01`, `--seed 42`, `--rate 0`, 65536 / 16384, `--max-lines 0`); (b) defaults for the lists too (`SRC_A,SRC_B` / `EURUSD,GBPUSD`) | **(a).** §10 writes them as required, and FR-15 names "no sources" as bad configuration. |
| Q6 | Exit codes | (a) 0 after a clean shutdown or `--help`; 2 for a bad command line (with usage); 1 for a start-up failure (port busy, an id the generator rejects); (b) 1 for every failure | **(a).** The usual convention, and the process test can tell the two failures apart. |
| Q7 | Stats output | (a) `format_stats` in `core` returns `name value` lines (`accepted 1234`, `rejected.ids 3`, ... `slow_clients 0`), `main` prints them to stdout; messages go to stderr; (b) one summary line | **(a).** Easy to read and to `grep` in the process test. |
| Q8 | All feeds finish (`--max-lines`) before any signal | (a) keep running and serving clients until SIGINT/SIGTERM; (b) shut down by itself | **(a).** One way to stop. `--max-lines` exists for tests, which stop the application themselves. |

#### 6.6.4 Tests

`tests/unit/core/cli_test.cpp` (named table rows):
- `CliAccepts/<row>`: `Minimal` (all defaults), one row per option set to a non-default value, `AllOptions`, `Help`, `ListenZero`.
- `CliRejects/<row>`: `NoArgs`, `MissingSources`, `MissingInstruments`, `EmptyList`, `EmptyItem` (`A,,B`), `DuplicateSource`, `BadId` (`EUR/USD`), `UnknownOption`, `StrayWord`, `MissingValue`, `RepeatedOption`, `PortNotNumber`, `PortTooBig` (65536), `PortNegative`, `PortTrailingGarbage` (`9000x`), `RatioBelowZero`, `RatioAboveOne`, `RatioNan`, `SeedNotNumber`, `RateNegative`, `IngestCapacityZero`, `PublishCapacityNotPowerOfTwo`, `PublishCapacityZero`, `MaxLinesNotNumber`. Each row also checks that the message names the option.
- `FormatStats.PrintsEveryCounter`: known counter values in, exact text out.
- `QuoteBookCurrent`: empty before the first update, equal to the last emitted update after each step (added to the M3 scenario checker, so every existing row checks it).

`tests/unit/engine/application_test.cpp` (in the test process, port 0):
- `EndToEnd/<row>`: rows `Default` (3 sources, 2 instruments, `invalid_ratio` 0.05, 500 lines per source), `TinyQueues` (ingest capacity 1, publish capacity 1: backpressure and conflation), `Paced` (`rate` 2000, 100 lines). A `TestClient` subscribes to every instrument, and a reader thread reads until EOF and counts the `OK`s; the test waits for both `OK`s and for `feeds_done()`, then calls `stop()`. Checks: the reader's last `BBO` per instrument equals `format_bbo(*books().find(i)->current())`; `seq` strictly increases per instrument; `received == published`; `processed == accepted`; `emitted == published + conflated`; `accepted + Σ rejected == sources × max_lines`; `slow_clients == 0`; the reader saw EOF.
- `StopBeforeFeedsFinish/<row>`: `DefaultQueues`, `TinyQueues` (added after the mutation run, see below). Unlimited lines; `stop()` once more than 100 updates were emitted; the same counter identities hold.
- `Application.StopIsIdempotentAndSafeWithoutStart`, `BusyPortThrowsBeforeAnyThread`, `SpoofSourceThrows`.

`tests/e2e/process_test.cpp` (executable `mda_e2e_tests`; it runs the built `mda_aggregator`, whose path is a compile definition; spawned with `posix_spawn` with an empty signal mask and SIGINT/SIGTERM at their defaults; stdout and stderr through pipes; a deadline on every wait):
- `Signals/<row>`: `Sigint`, `Sigterm` (`--rate 1000`, `SUBSCRIBE EURUSD`), `SigintUnderLoad` (unpaced, both queues of size 1, `SNAPSHOT GBPUSD`; added after the mutation run). Read the readiness line, send the command and read its reply, send the signal; expect exit code 0, every counter name, and the counter identities in the printed values; the client sees EOF.
- `Process.SecondSignalDuringShutdownIsIgnored` (added after the mutation run): `--rate 1`, SIGINT, wait for `stopping on SIGINT` on stderr, SIGINT again; exit code 0 and balanced counters.
- `BadCommandLine/<row>`: `NoSources`, `UnknownOption`, `BadPort`: exit code 2, the message and the usage on stderr, nothing on stdout.
- `Process.HelpExitsZero`, `Process.BusyPortExitsOne`, `Process.SpoofSourceExitsOne`.

#### 6.6.5 Mutation check (results)

18 mutations, each applied alone, built and run against both test executables. The first run had 5 survivors; three tests were added for them (marked above), and the survivors were re-run five times.

| Mutation | Result | Caught by / why not |
|---|---|---|
| Start upstream first (feeds, aggregator, publisher) | not caught: **equivalent** | Quotes wait in the ingest queue, and updates in the ring, until their consumer starts. Downstream-first only avoids that wait |
| No `request_stop` loop before the joins | not caught: **equivalent** | `FeedHandler::stop()` requests the stop itself; the handlers then stop one after another instead of together, which is only slower |
| `aggregator_.stop()` before the feeds are joined | not caught: **equivalent** (8 of 10 runs; see the open point) | A push into the closed queue fails and the handler stops; `accepted` counts only successful pushes, so every accepted quote is still processed (DD-20 Q3). The §7 order is defence in depth |
| `publisher_.stop()` before `aggregator_.stop()` | caught 5/5 after the fix (missed before) | `StopBeforeFeedsFinish/TinyQueues`: the aggregator has updates to flush into a ring nobody drains |
| No `publisher_.stop()` | caught | `StopBeforeFeedsFinish`, `StopIsIdempotent…` (the ring is never drained) |
| Block the signals after `start()` | caught 5/5 after the fix (missed before) | `SecondSignalDuringShutdownIsIgnored`. The first signal always reaches `main`, because on Linux `sigwait` unblocks it in the waiting thread, and the kernel tries the main thread first |
| Print the stats before `app.stop()` | caught 5/5 after the fix (missed before) | `Signals/SigintUnderLoad`: in-flight quotes and pending updates unbalance the counters |
| No flush of the readiness line | caught | `Signals/*` (deadline) |
| Exit code 1 for a bad command line | caught | `BadCommandLine/*` |
| `current()` with `seq` 1 | caught | `EndToEnd/*`, M5 scenario rows |
| `current()` with the wrong `ts_ns` | caught | `QuoteBookScenario/*` (the new per-step check) |
| `format_stats` without `received` | caught | `FormatStats`, `Signals/*` |
| `--listen` parsed into 32 bits | caught | `CliRejects/PortTooBig`, `BadCommandLine/BadPort` |
| Any publish capacity ≥ 1 | caught | `CliRejects/PublishCapacityNotPowerOfTwo` |
| NaN ratio accepted | caught | `CliRejects/RatioNan` |
| Duplicate ids accepted | caught | `CliRejects/Duplicate*` |
| Repeated option accepted | caught | `CliRejects/Repeated*` |
| Every source gets the same seed | not caught (8 of 9 runs; see the open point): **gap, accepted** | No test looks at which stream each source gets. Identical streams are still valid input; it would show only as identical quotes from every source |

**Open point:** in the repeated runs, `aggregator-before-feeds` failed once in 2 of 10 runs and `seed-not-per-source` in 1 of 9. The script printed only "caught", not which test failed, and neither result has been reproduced since: 0 in 4 further runs of each, 0 in 20 rounds of both full suites and 15 rounds of the M8 suites on unchanged code. Some test may fail intermittently under load. It is recorded here and not explained away.

### 6.7 Book log (M8 follow-up, decided in review: DD-25)

Added after the M8 demo to make the BBO computation visible (#91–#92). All four recommendations were accepted.

| Piece | Area | Role |
|---|---|---|
| `QuoteBook::quotes()` | `core` | Read-only access to the latest quote per source, in first-seen order |
| `format_book(book, status, source)` | `core` (`book_log.hpp/.cpp`) | One line, pure: `seq=41 EURUSD changed by SRC_B \| SRC_A 0.9996/1.0005 \| SRC_B 1.0004/1.0008 \| best bid 1.0004 SRC_B, best ask 1.0005 SRC_A`, plus `, crossed` when the best bid is above the best ask. The best is `current()`, the image last emitted; prices are printed in the shortest exact form, as in `BBO` lines |
| `AggregatorCore::set_book_observer` | `core` | An optional `std::function` called after every applied quote with the book, the `ApplyStatus` and the quote's source. Unset by default: one empty-function test per quote |
| `Aggregator::set_book_log(std::ostream&)` | `engine` | Connects the observer to a stream before `start()`; the aggregator thread writes every line |
| `Application` | `engine` | Opens `std::ofstream book_log_` from `--book-log` (declared before the aggregator, so it outlives it) and flushes it in `stop()` after the aggregator has been joined |

Risks: the log slows the aggregator (I/O on its thread, NFR-4), so it is off by default and documented for use with `--rate`; a path that cannot be opened fails before any thread starts.

Tests: `FormatBook/<row>` (first quote, best from two sources, unchanged, out of order, crossed, exact prices); `AggregatorCoreObserver.SeesEveryAppliedQuote`; `CliAccepts/BookLog`, `CliRejects/BookLogEmpty`; `BookLog.EveryLineHasTheCorrectBest` (a real run of 3 sources × 300 lines: every line's best bid is the highest listed bid and belongs to the named source, the best ask the lowest listed ask, `crossed` exactly when bid > ask; the line count equals `processed`, the `changed` lines equal `emitted`, and the last line per instrument shows the final view); `BookLog.UnwritablePathThrows`; `Process.UnwritableBookLogExitsOne`.
Mutation check: 7 mutations (best taken from the first source, observer called only on changes, status words swapped, no `crossed` suffix, no flush in `stop()`, best bid as the minimum, log not wired up), all caught.

---

## 7. Clean shutdown sequence

```mermaid
sequenceDiagram
  participant M as main
  participant FH as FeedHandlers (N)
  participant IQ as Ingest MPSC
  participant AG as Aggregator
  participant PQ as Publish SPSC
  participant PB as Publisher
  M->>M: sigwait() returns SIGINT
  M->>FH: request_stop() on every handler
  FH-->>M: threads exit (join)
  M->>IQ: close()
  AG->>IQ: pop_batch drains remainder → closed
  AG->>PQ: flush pending-publish queue in order until empty
  AG->>PQ: close() after the last push
  AG-->>M: thread exits (join)
  PB->>PQ: drain until closed and empty
  PB->>PB: close client sockets (nothing is buffered)
  PB-->>M: thread exits (join)
  M->>M: print final stats, return 0
```
A feed handler blocked on a full ingest queue gets its push through, because the aggregator is still popping at that point. Its `push_for` waits in 100 ms slices, so it also returns if nothing drains (§6.4.3). The order is upstream to downstream, so nothing accepted is lost and no thread waits on a queue that will never be fed again.

---

## 8. One tick, end to end

```mermaid
sequenceDiagram
  autonumber
  participant FH as FeedHandler B thread
  participant IQ as Ingest MPSC queue
  participant AG as Aggregator thread
  participant PQ as Publish SPSC queue
  participant PB as Publisher thread
  participant CL as Client subscribed to EURUSD

  FH->>FH: generator writes "SRC_B,EURUSD,1.0842,1.0845,T0"
  FH->>FH: parse fields (V-1)
  FH->>FH: validate V-2…V-6, stamp recv_ns = T1
  alt invalid
    FH->>FH: ++rejected[rule], drop
  else valid
    FH->>IQ: push_for(Quote) — waits while full (backpressure to the source)
  end
  IQ-->>AG: pop_batch() wakes (not_empty)
  AG->>PQ: flush pending-publish queue first (in order, while space)
  AG->>AG: book = books[EURUSD] (create if new)
  AG->>AG: V-7: ts ≥ stored ts for SRC_B? else drop
  AG->>AG: store quote[SRC_B], recompute best bid/offer in O(sources)
  alt best bid/offer unchanged
    AG->>AG: done (nothing emitted)
  else best changed
    AG->>AG: ++seq[EURUSD], build BestQuoteUpdate
    alt pending queue empty and ring has space
      AG->>PQ: try_push(update) succeeds
    else pending not empty or ring full
      AG->>AG: pending[EURUSD] = update (replace in place, keep FIFO slot)
    end
  end
  PQ-->>PB: poll tick drains ring
  PB->>PB: cache[EURUSD] = update
  PB->>CL: send() "BBO,seq,EURUSD,..." to each EURUSD subscriber
  Note over PB,CL: send would block or is partial → disconnect (FR-11)
```

**Worked example.** Book state for EURUSD before the tick: A 1.0841/1.0846, C 1.0840/1.0844, so the best bid is 1.0841 (A) and the best offer 1.0844 (C). Tick B 1.0842/1.0845 arrives. The new best bid is **1.0842 (B)**; the best offer is unchanged at 1.0844 (C). The best changed, so one `BestQuoteUpdate` is emitted with EURUSD's seq+1.

---

## 9. Components and testability

| Component | Kind | Test approach |
|---|---|---|
| `Quote`, `BestQuoteUpdate` | value types | n/a |
| `LineParser`, `validate()` | pure functions | table-driven unit tests (every rule, every boundary) |
| `QuoteBook` | single-threaded class | unit tests: replace, best across sources, ties, crossed flag, out-of-order |
| `BoundedMpscQueue<T>` | template | unit tests: **blocking when empty** (the consumer stays blocked until a push, and is woken by a push or `close()`), blocking when full (the producer is woken by a pop or `close()`), close/drain semantics; plus multi-producer stress under TSAN |
| `SpscRing<T>` | template | unit tests plus 1×1 stress under TSAN (ordering, wrap-around, full/empty) |
| `PendingPublishQueue` | single-threaded class | unit tests: FIFO order, replace in place keeps slot, at most one entry per instrument, flush stops at the first failed push |
| `Aggregator` | thread plus core | tests drive its `process(batch)` core directly with no threads, including a tiny ring to force conflation and check publish order; one threaded test with the real queues |
| `FeedHandler` | thread plus generator | threaded unit tests with a real ingest queue: counts per rule against the generator's tags, backpressure, stop in every state (§6.4.6) |
| `Publisher` | thread plus sockets | integration test: `SNAPSHOT <instr>` (known/unknown), `SUBSCRIBE <instr>` (image then stream, only the subscribed instrument), bad command, slow-client disconnect |
| `QuoteGenerator` | pure class (`sim`) | seeded; base price ± a random offset; fixed invalid lines at a ratio; same seed gives the same lines; every line checked against the parser and validator |
| `Application` | wiring | end-to-end: start the app with simulated sources, subscribe, send SIGINT, check exit 0 and the final view |

---

## 10. Configuration (CLI)
```
mda_aggregator --sources SRC_A,SRC_B,SRC_C --instruments EURUSD,GBPUSD,USDJPY
               [--invalid-ratio 0.01] [--crossed-pct 0] [--seed 42] [--rate 0]
               --listen 9000 [--ingest-capacity 65536] [--publish-capacity 16384]
               [--max-lines 0] [--book-log PATH] [--help]
```
Changed in review (DD-22): `mda_feed_sim` and the `--source ID=host:port` options are removed. Source *i* in `--sources` gets the seed `seed + i`. The publisher keeps `--listen` (DD-23: TCP on 127.0.0.1). `--rate` is lines per second per source, 0 = unpaced (DD-23 Q7).
Added in M8 (DD-24): `--listen` is optional (default 9000) and accepts 0 (any free port); `--max-lines` per source, 0 = no limit (for tests); `--help`. Options are `--name value`, each at most once (Q4). Exit codes: 0 after a clean shutdown or `--help`, 2 for a bad command line, 1 for a start-up failure (Q6). The parser is `parse_args` in `core` (§6.6). `--book-log PATH` writes the book log of FR-17 (DD-25, §6.7); an empty path is rejected, and a path that cannot be opened is a start-up failure (exit code 1).
Added after submission (DD-30): `--crossed-pct N`, a whole number 0–100, default 0. Each valid line quotes away from the market with chance N%: even-numbered sources (0, 2, …) above, their bid over every normal offer, and odd-numbered sources below, their offer under every normal bid, so the book is crossed while that quote is the source's latest. N is a per-line chance, not the share of crossed books: with three sources, 1 gives about 2–3% crossed books, 10 about 27% and 100 almost all (only an instrument's first quote cannot cross). A value above 100, negative, fractional or not a number is a bad command line (exit code 2).

---

## 11. Optional extensions: where they plug in
| Extension | Hook |
|---|---|
| Out-of-order updates | V-7 in `QuoteBook::apply` (planned as part of the core). |
| Stale quote expiry | An injected `IClock`, plus a TTL check when the aggregator computes the best price. The aggregator wakes on a timer (`pop_batch` with a timeout) so expiry still happens when no updates arrive. |
| Async consumers / backpressure | Already structural: ordered conflation in front of the SPSC ring, and slow-client disconnect. Next steps: per-client conflation instead of disconnect, credit-based flow control. |
| Benchmarking | `recv_ns` is carried end to end, so the publisher can histogram latency. A `bench/` target runs the generators flat out (they are unpaced since DD-22). |
| Logging / monitoring | `Stats` counters printed at shutdown. A logger interface, or a metrics endpoint separate from the client protocol, can be added without touching the core. |
| Scaling | Shard instruments by hash across K aggregator threads, each with its own MPSC and SPSC queues. The `QuoteBook` code doesn't change. |

---

## 12. Out of scope and known limitations
- No authentication or TLS. Localhost only.
- Sources are simulated in-process (DD-22): there is no network feed, reconnect or feed-side TCP backpressure. A real feed replaces the generator inside `FeedHandler`; everything from the parser on stays.
- No persistence or recovery: the view is rebuilt from the feeds after a restart.
- Prices are `double`: we only compare them, never do arithmetic on them. Fixed-point ticks are the production alternative.
- Linux only (POSIX sockets, `poll`, `sigwait`).
- Strings in queue elements allocate memory. Fixed-size ids are a later optimisation.
- No `UNSUBSCRIBE`: a client stops a subscription by disconnecting.
- A slow client's last line may be cut short: a partial send is followed by the disconnect (DD-23). One `send` per line per subscriber; batching the lines of one drain per client is the throughput upgrade.
- An exception escaping the aggregator thread (e.g. `std::bad_alloc`) is not caught and ends the process through `std::terminate`: the books may be half-updated, so failing fast is the honest outcome (DD-21, Q8).
- Conflated subscribers miss intermediate values. They always get the latest one, and they can detect the gap through `seq`.
- On a price tie, the source named as best depends on arrival order across feed-handler threads (FR-6), so `bid_src`/`offer_src` can differ between runs. The prices never do.

## 13. Effect on the time budget
**Changed in review (DD-22, DD-23, DD-19):** the TCP ingest was dropped, the publisher kept only a lean TCP version, and no scope is cut to fit the budget; the time actually taken is in [time-log.md](time-log.md). The original estimate, kept for the history: ~~Real TCP transports in both directions add about 2–2.5 hours compared with the roadmap's in-process design. Removing FR-10 and FR-12 saves a little of that, so the total is about 10 hours. To stay near budget the core comes first (M2–M4 need no sockets), and the roadmap milestones are re-sequenced to match this document.~~

## 14. Review decisions (resolved open questions)
| # | Question | Decision |
|---|---|---|
| 1 | Crossed book across sources: suppress, or publish and flag? | **Publish and flag** (`crossed=1`). |
| 2 | Equal timestamps from the same source: last arrival wins, or reject? | **Keep the last value** (last arrival wins). |
| 3 | Conflate for subscribers, or deliver every change? | **Conflate**, with **ordered publication once the ring has space** (§6.1). |
| 4 | Price tie between sources (FR-6): timestamp-based priority, or keep the current source? | **Keep the current source** until another strictly improves the price. Only the best price matters, so no extra machinery for ties (DD-16). |
| — | Client commands | Only `SNAPSHOT <instrument>` and `SUBSCRIBE <instrument>`. All-instrument `SNAPSHOT`, `GET`, `STATS` and the snapshot file are removed (FR-10, FR-12). |
| — | MPSC tests | Must include **blocking when empty** (§9). |
