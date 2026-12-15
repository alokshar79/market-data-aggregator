# Design

Bare section numbers (§4) refer to this document; references to the specification say "requirements §n".

This document explains **why** the aggregator is built the way it is. [requirements.md](requirements.md) says **what** it does (FR/NFR/V ids, protocols, pseudocode), and [ai-usage/design-decisions.md](../ai-usage/design-decisions.md) records every decision (DD-n) with the options offered. Each claim below names the code or test that backs it.

| The brief (§5–§6) asks for | Section |
|---|---|
| Architecture, component responsibilities, a diagram | [1](#1-architecture-and-components) |
| Data flow | [2](#2-data-flow-and-lifetime) |
| Concurrency model | [3](#3-concurrency-model) |
| Cost and latency of one tick | [4](#4-cost-of-one-tick), [5](#5-latency-added-by-timed-waits) |
| Key decisions and alternatives considered | [6](#6-key-decisions-and-alternatives) |
| Assumptions | [7](#7-assumptions-and-validation) |
| Error handling and resource management | [8](#8-error-handling-and-resources) |
| Testing | [9](#9-testing-strategy) |
| Optional extensions | [10](#10-optional-extensions-status) |
| Known limitations, production evolution | [11](#11-limitations-and-known-gaps), [12](#12-production-evolution) |

The time breakdown is in [time-log.md](time-log.md).

---

## 1. Architecture and components

A pipeline of four thread roles joined by two bounded queues (DD-5). The diagram is the one in [requirements §1](requirements.md#1-goal-and-shape).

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

| Component | Area | Thread | Responsibility | Code |
|---|---|---|---|---|
| `QuoteGenerator` | `sim` | (feed's) | Writes synthetic feed lines (requirements §5.1) (base price ± 0.01 % with a 0.03 % spread, so never crossed across sources (DD-29), except for the `--crossed-pct` share of lines quoted away from the market (DD-30); and one of eight fixed invalid lines at `--invalid-ratio`), seeded per source | `src/sim/quote_generator.cpp` |
| `parse_quote_line`, `validate` | `core` | (feed's) | V-1 parsing with `from_chars`; the stateless rules V-2…V-6 | `src/core/parser.cpp`, `src/core/validation.cpp` |
| `FeedHandler` | `engine` | 1 per source | Generate → parse → validate → stamp `recv_ns` → `push_for` into the ingest queue; count rejects | `src/engine/feed_handler.cpp` |
| `BoundedMpscQueue<Quote>` | `queue` | — | Ingest: blocks producers when full (backpressure), the consumer when empty | `include/mda/queue/bounded_mpsc_queue.hpp` |
| `QuoteBook(s)` | `core` | (aggregator's) | Latest quote per source, best bid/offer, V-7, per-instrument `seq` | `src/core/quote_book.cpp` |
| `PendingPublishQueue` | `core` | (aggregator's) | Ordered conflation in front of the ring (requirements §6.1) | `include/mda/core/pending_publish_queue.hpp` |
| `AggregatorCore` / `Aggregator` | `core` / `engine` | 1 | All decisions without a thread / the loop and shutdown around them (DD-21) | `include/mda/core/aggregator_core.hpp`, `src/engine/aggregator.cpp` |
| `SpscRing<BestQuoteUpdate>` | `queue` | — | Publish: lock-free, never blocks | `include/mda/queue/spsc_ring.hpp` |
| `Publisher` | `engine` | 1 | `poll` loop on 127.0.0.1: commands, latest-line cache, fan-out, slow-client drop | `src/engine/publisher.cpp` |
| `Fd`, TCP helpers | `net` | — | RAII descriptor, listen/accept/non-blocking send | `include/mda/net/fd.hpp`, `src/net/tcp.cpp` |
| `Application`, `main` | `engine`, `apps` | main | Wiring, signal mask, `sigwait`, ordered shutdown, stats printout | `src/engine/application.cpp`, `apps/mda_aggregator.cpp` |

`core`, `queue` and `sim` do no I/O and start no threads (NFR-6), so all the domain logic is tested without sockets or timing. Only `engine` combines threads, queues and the network.

## 2. Data flow and lifetime

**One tick** ([requirements §8](requirements.md#8-one-tick-end-to-end) has the sequence diagram):
1. A feed thread generates a line, parses and validates it, stamps `recv_ns` (steady clock) and pushes the `Quote`. Invalid lines are counted per rule and dropped (FR-4).
2. The aggregator pops up to 512 quotes per wake-up (`Aggregator::kMaxBatch`), flushes anything pending, then applies each quote to its instrument's book.
3. If the best bid or offer changed (price or source, FR-7, DD-18), the book emits a `BestQuoteUpdate` with the next `seq`. It goes to the ring, or behind what is pending, where it may conflate (requirements §6.1).
4. The publisher drains the ring, caches the formatted `BBO` line per instrument and sends it to each subscriber with one non-blocking `send`.

**Start and stop.** `Application::start` starts downstream first (publisher, aggregator, feeds), so nothing waits for a consumer that does not run yet. `stop` runs upstream to downstream ([requirements §7](requirements.md#7-clean-shutdown-sequence)): signal every feed, join them, close the ingest queue, let the aggregator drain it, flush pending updates and close the ring, then let the publisher drain the ring and close its clients (`src/engine/application.cpp`). Every quote accepted into the ingest queue is aggregated, and every update is handed to the publisher (FR-14; `StopBeforeFeedsFinish.CountersBalance`).

**Ownership.** `Application` owns everything and declares its members in construction order: `Stats`, the book-log stream, the queues, then publisher → aggregator → feed handlers (`include/mda/engine/application.hpp`). Components hold references to things declared before them. Destruction runs in reverse, so even when a constructor or `start()` throws, the feed handlers stop first and the shutdown order still holds. `FeedHandler` is held by `unique_ptr` because it is not movable.

## 3. Concurrency model

The only objects two threads touch are the two queues, `Stats`, the atomic stop and state flags, the signal state and the book-log stream. Everything else has exactly one owner thread.

| Shared state | Between | Mechanism | Why it is race-free | Backed by |
|---|---|---|---|---|
| Ingest queue | N feeds → aggregator | One `std::mutex` over the deque and `closed_`; condvars `not_empty_`/`not_full_` with predicate waits | All state is read and written under the mutex; a missed wake-up is impossible because the predicate is re-checked under the lock | `BoundedMpscQueueBlockingTest.*`, `BoundedMpscQueueStressTest.ManyProducersKeepPerProducerOrderAndLoseNothing` (tsan) |
| Publish ring | aggregator → publisher | `tail_` written only by the producer, `head_` only by the consumer; slot written before a release store of `tail_`, read after an acquire load (and the mirror for `head_`); indices on separate 64-byte lines | A slot is never accessed by both threads at once: the release/acquire pair orders the slot write before the read | `SpscRingStressTest.*` (tsan). Weakening the `tail_` store to relaxed passed every value check on x86 and was caught only by tsan (M4 mutation) |
| Ring's `closed_` | aggregator → publisher | Release store after the last push; the publisher reads `closed()` (acquire) **before** the drain that must come back empty | Anything pushed before `close()` is visible to that drain, so nothing is left behind (requirements §6.2.2) | `SpscRingStressTest.ConsumerSeesEveryItemPushedBeforeClose`, `Publisher.ShutdownDrainsRingUntilClosed` |
| Quote books, pending queue | — | Owned by `AggregatorCore` on the aggregator thread; no locks | Not shared. `Application::books()` is read only after `stop()` has joined the thread | `EndToEnd.SubscriberEndsWithFinalView` |
| Publisher clients and cache | — | Publisher thread only | Not shared | `Publisher.*` |
| `Stats` | all threads | Relaxed `fetch_add` counters, grouped by writer, each group `alignas(64)` | Counters carry no other data, so relaxed is enough; the final printout reads them after the joins, which give happens-before | `Signals.ExitsZeroAndPrintsStats` checks that the printed counters balance |
| Stop flags | main → feed / publisher | `std::atomic<bool>` | Checked between lines and in every timed wait | `FeedHandlerTest.StopWhileBlockedOnFullQueue`, `Publisher.StopWithOpenRingReturns` |
| SIGINT/SIGTERM | kernel → main | Blocked in `main` before any thread exists; only `main` calls `sigwait` | Threads inherit the mask, so no thread is ever interrupted and no async handler exists | `Process.SecondSignalDuringShutdownIsIgnored` |
| Book log stream | aggregator → main | Opened before `start()`, written only by the aggregator thread, flushed by `main` after the join | One writer; the join orders the last write before the flush | `BookLog.EveryLineHasTheCorrectBest` |

Every test suite also runs under the `tsan` preset (NFR-3).

## 4. Cost of one tick

Symbols: *L* = line length (≤ 256, `kMaxLineLength`), *S* = sources that have quoted the instrument, *I* = instruments, *P* = instruments with an update pending (≤ *I*, requirements §6.1 rule 4), *f* = pending updates moved to the ring by a flush, *C* = connected clients, *k* = subscriptions of one client, *M* = subscribers of the instrument.

| Step | Cost | Why (code) |
|---|---|---|
| Generate, parse, validate | O(*L*) | One pass over the line; ids ≤ 32 chars (`parse_quote_line`, `validate`). The ids are copied into two `std::string`s, which allocate when an id is longer than the small-string buffer |
| Ingest push / pop | O(1) amortised | Deque push under the mutex; pop takes up to 512 quotes per lock |
| Find the book | O(1) average | `std::unordered_map` keyed by instrument (`QuoteBooks::apply`) |
| Apply to the book | **O(*S*)** | Linear search for the source, then one scan per side for the best (`QuoteBook::apply`, `select_best`). *S* is at most the number of configured sources, so a plain vector scan is enough |
| Publish, **nothing pending** | **O(1)** | `PendingPublishQueue::publish`: the flush finds nothing, then one `try_push` moves the update into a ring slot |
| Publish, **updates pending** | **O(1 + *f*)**, amortised O(1) | The flush first moves the *f* oldest updates that fit (each update is moved once in its life, so this is paid once per update). Then, if the ring is still full: one failed `try_push`, and a hash lookup that replaces the instrument's value in place or appends it to the FIFO. Worst case for one tick *f* ≤ *P* ≤ *I* |
| Publisher fan-out | O(*C* · log *k*) + *M* `send` calls | Format once, cache it, then scan every client's `std::set` (`Publisher::drain_ring`). An index instrument → subscribers would make it O(*M*) (DD-23 Q6) |

**End to end:** O(*L* + *S* + *C* log *k*) plus *M* system calls, with or without pending updates. Pending updates change **when** an update leaves, not the cost per tick, because the flush cost is spread over the updates it moves. With `--book-log`, each quote also costs an O(*S*) format and a file write on the aggregator thread. None of this has been measured; NFR-5's targets are goals only (§11).

## 5. Latency added by timed waits

Three waits have timeouts. Only the publisher's is on every update's path.

| Wait | Timeout | When it adds latency | Added per update |
|---|---|---|---|
| Publisher `poll` (`Publisher::kPollInterval`) | 1 ms | **Always.** The ring has no file descriptor, so a push does not wake `poll`. The update waits until `poll` returns on a client event or at the timeout | **0 to 1 ms**, about 0.5 ms on average when clients are quiet, plus the kernel's timer slack |
| Aggregator `pop_batch_for` (`Aggregator::kFlushInterval`) | 1 ms | Only while updates are pending **and** no quotes arrive: the next flush is at the timeout. While quotes flow, every batch flushes before and after (requirements §6.1 rule 3) | Up to 1 ms more on the conflation path, so up to about 2 ms in all |
| Feed `push_for` (`FeedConfig::poll_interval`) | 100 ms | Never. A pop from a full queue wakes waiting producers at once (`notify_all`); the timeout only lets the feed see its stop flag | 0 |

The waits without a timeout add only a wake-up. The aggregator's `pop_batch` when nothing is pending is woken by `notify_one` on each push.

**Floor and ceiling.** The design adds no fixed minimum: an update that reaches the ring just before `poll` returns goes out at once. The ceiling is about 1 ms on the normal path and 2 ms on the conflation path, plus queueing. So NFR-5's "p99 < 1 ms at 10k updates/s" is **unlikely to hold as built**: with quiet clients the poll wait alone is close to uniform on 0–1 ms. This has not been measured.

**The fix, if latency matters:**
- Give the ring a wake-up: an `eventfd` that the aggregator writes when it pushes into an empty ring, in the publisher's `poll` set. That is one system call per burst on the aggregator's path.
- Or busy-poll the ring on a dedicated core.

The same timers cost idle CPU: the publisher wakes 1000 times a second even with no traffic.

The self-review (M10) lists every latency point on the path, with cause, gain, cost and a recommendation, none implemented: [review-summary.md §6](review-summary.md#6-latency-points-not-implemented). It adds one not covered here: accepted client sockets do not set `TCP_NODELAY`, so Nagle's algorithm can hold a streamed line.

## 6. Key decisions and alternatives

| Decision | Chosen | Alternatives rejected, and why | Cost accepted |
|---|---|---|---|
| **Pipeline** (DD-5, overriding DD-4) | Feeds → MPSC → **one** aggregator → SPSC → publisher | *Direct calls under per-instrument locks* (the AI's first roadmap): least code, but locks in the logic, and it hides backpressure and the shutdown order between stages. *K sharded aggregators*: scales, but more than the brief needs | One aggregator thread is the throughput ceiling. Two queue hops |
| **Sources in-process** (DD-22) | A seeded `QuoteGenerator` per feed thread, writing feed-format **text** (requirements §5.1) that the feed parses | A simulator process over loopback TCP with reconnect (FR-3), fully designed and then dropped: the brief says sources may be simulated in the application. *Structs instead of text*: the parser and V-1 would run only in unit tests | No network ingest behaviour (framing, reconnect, TCP backpressure) |
| **Lean TCP publisher** (DD-23) | One `poll` loop and **no output buffers**: one non-blocking `send` per line, and a client that cannot take it whole is dropped. The kernel's send buffer is the slow-client limit | *TCP with a 1 MiB buffer per client*: partial-write bookkeeping and `POLLOUT`. *In-process callbacks*: a slow callback stalls everyone. *A queue per subscriber*: needs demo-client threads to make output visible, for only ~90 fewer lines | A dropped client's last line may be cut short. One `send` per line per subscriber |
| **Ordered conflation** (DD-10) | A FIFO of instruments plus the latest update each. New updates never overtake, conflation **keeps the slot**, and `seq` is per instrument | *Unordered dirty set* (the AI's draft): no order. *Move to the back on conflation*: a busy instrument could starve. *Block the aggregator*: violates NFR-4. *Deliver every change* (a queue per client): unbounded memory or a blocked publisher | Subscribers miss intermediate values; they see the gap in `seq` |
| **Mutex MPSC, lock-free SPSC** (DD-7, DD-20) | Ingest: mutex + 2 condvars, batch pop. Publish: lock-free ring | Ingest needs blocking on both sides (backpressure, an idle consumer), which a condvar gives directly. A lock-free MPSC is harder to get right and would still need a wait mechanism, so it is not a drop-in. The publish side never blocks, so a small acquire/release ring suffices and the aggregator never locks on output | Lock contention at high rates, unmeasured. The ring has no wake-up (§5) |
| **Tie rule** (DD-16, overriding the AI's recommendation) | The holder keeps the best until another source **strictly** improves the price. If the holder moves away, the first source seen wins | *Time priority on `ts_ns`*, *per-side time at price* (the AI's recommendation), *arrival priority*: all add state, and comparing timestamps across sources depends on their clocks. Only the best price matters | On a tie, the named source depends on thread arrival order, so tests compare prices |
| **Signals** (DD-24, requirements §4) | Block SIGINT/SIGTERM in `main` before any thread starts, then `sigwait` | *An async handler* setting a flag (requirements §4): needs async-signal-safe code and a way to wake `main`. *An RAII mask class* (Q1b): the mask is never restored, so ~10 lines in `main` suffice | POSIX only |
| **Book log** (DD-25) | An optional observer on `AggregatorCore` and a pure `format_book`; `--book-log PATH` writes one line per applied quote | *A `BOOK` client command*: the publisher would need every source's quotes and the protocol would change. *An input log with an offline checker*: a second tool | I/O on the aggregator thread, so it is a debug option, used with `--rate` |

## 7. Assumptions and validation

The rules are V-1…V-7 in [requirements §2.2](requirements.md#22-validation-rules). The reasons behind them:
- **Stateless rules run in the feed threads** (in parallel, close to the source), so invalid data never reaches the aggregator (FR-4). Only V-7 needs stored state and runs in the book.
- **V-3:** a source may only quote as itself, so one feed cannot overwrite another's quotes.
- **A crossed quote from one source is rejected (V-5), a locked one is accepted.** A book crossed **across** sources is real information: published with `crossed=1`, not suppressed.
- **Equal timestamps from one source: the last value wins.** Older ones are dropped as out of order (V-7).
- **Prices are `double`, only compared, never computed**, so exact comparison is intended (`QuoteBook::apply`).
- **`ts_ns` is the source's event time** (system clock, kept strictly increasing per source by the feed). **`recv_ns`** is a steady-clock stamp for in-process latency (DD-22 Q7).
- **Instruments appear on first quote** (FR-8). **Sources are never removed**: a silent source keeps its last quote in the book (§11).
- **An update's timestamps come from the quote that triggered it** (DD-15). `seq` starts at 1 per instrument (DD-17).

## 8. Error handling and resources

- **Bad command line:** exit 2 with the usage text (`BadCommandLine.*`). **Start-up failures** (busy port, a source the generator rejects, an unwritable book log) throw **before any thread starts**, and the process exits 1 (`Application.BusyPortThrowsBeforeAnyThread`, `Process.BusyPortExitsOne`, `Process.UnwritableBookLogExitsOne`).
- **Bad input is data, not an error:** counted per rule and dropped (`FeedHandlerCountTest.CountsMatchGeneratorTags`).
- **Clients:** a bad command gets `ERR` and the connection stays open. A slow or vanished client is dropped. `send` uses `MSG_NOSIGNAL`, so a closed peer never raises SIGPIPE (`Tcp.SendLineToClosedPeerReturnsFalseWithoutSigpipe`).
- **An exception escaping a worker thread** ends the process through `std::terminate`. The books may be half-updated, so failing fast is the honest outcome (DD-21 Q8).
- **Resources:** every descriptor is an `Fd` (RAII, move-only). Every `std::thread` is joined in `stop()` or the destructor, and `stop()` is idempotent (`*Lifecycle.*` tests). There is no raw `new`/`delete`. asan runs with leak detection.

## 9. Testing strategy

410 tests (GoogleTest) in two executables, run under `debug`, `asan` (with UBSan) and `tsan`, plus a Clang build. ctest stops any test after 120 s, so a missed wake-up fails instead of hanging.

| Technique | What it buys | Example |
|---|---|---|
| Named table tests | Every rule and boundary is a row with a readable name | `ValidateTest.ReportsFirstBrokenRule`, `CliRejects.FailsNamingTheOption` |
| Scenario tables | Stateful classes: each row is a sequence of steps, and invariants are checked on every step | `QuoteBookScenario.EmitsExpectedUpdates`, `AggregatorCoreScenario.PublishesInOrder` |
| Seams instead of threads | `try_push` is a callable, so a fake or scripted ring drives the core with no threads | `AggregatorCoreScriptedRing.*` |
| Wait counters, not sleeps | `waiting_producers()` / `consumer_waiting()` prove a thread is inside its wait; spins have a 10 s deadline that fails rather than hangs | `BoundedMpscQueueBlockingTest.*`, `tests/unit/thread_helpers.hpp` |
| Tagged generated data | Each generated line carries the rule it breaks, so counts are compared exactly | `QuoteGeneratorTest.EveryLineMatchesItsTag`, `FeedHandlerCountTest.CountsMatchGeneratorTags` |
| Loopback sockets on port 0 | Real protocol tests, ordered by replies, not timing | `Publisher.*` |
| In-process end to end | The whole `Application`: final view, counters, book log re-checked line by line | `EndToEnd.SubscriberEndsWithFinalView`, `StopBeforeFeedsFinish.CountersBalance`, `BookLog.EveryLineHasTheCorrectBest` |
| Process tests | The real binary: readiness line, SIGINT/SIGTERM, exit codes, printed stats | `Signals.ExitsZeroAndPrintsStats`, `Process.*` (`tests/e2e/process_test.cpp`) |

The suite has one sleep: `FeedHandlerTest.BlockedQuoteSurvivesPushTimeouts` waits 50 ms. A correct handler passes whatever its length.

**Mutation checks.** At each milestone the AI broke the code on purpose, one change at a time, to see whether a test fails. The mutations were not committed.

| Milestone | Mutations | Caught | Not caught, and why | Details |
|---|---|---|---|---|
| M3 book | 2 | 2 | — | [review log M3](../ai-usage/review-log.md#m3-quotebook-and-pendingpublishqueue) |
| M4 queues | 4 | 4 | — (two caught as hangs by the timeout, one only by tsan) | [review log M4](../ai-usage/review-log.md#m4-queues) |
| M5 aggregator | 7 | 7 | — but the scenario table alone missed two, which led to the scripted-ring tests. The before-batch flush is caught only because the script counts calls | [requirements §6.3.5](requirements.md#635-tests) |
| M6 feeds | 13 | 12 | The guard that keeps timestamps increasing when the clock steps back (needs an injected clock) | [requirements §6.4.6](requirements.md#646-tests-mda_tests-no-sockets) |
| M7 publisher | 17 | 15 | The `closed()`-after-drain race (not caught in 300 runs); one equivalent mutation | [requirements §6.5.6](requirements.md#656-tests-mda_tests-loopback-sockets-on-port-0) |
| M8 application | 18 | 14 | Three shutdown-order mutations are **equivalent** (the requirements §7 order is defence in depth); one gap accepted (every source on the same seed). Three tests were added for first-run survivors | [requirements §6.6.5](requirements.md#665-mutation-check-results) |
| Book log | 7 | 7 | — | [requirements §6.7](requirements.md#67-book-log-m8-follow-up-decided-in-review-dd-25) |

## 10. Optional extensions: status

| Brief extension | Status | Where |
|---|---|---|
| Out-of-order updates | **Done:** V-7, older quotes dropped and counted | `QuoteBook::apply`, `QuoteBooks.OutOfOrderIsReportedAndCreatesNothing` |
| Stale quote expiry | **Not done.** Hook: an injected clock and a TTL check in the best-price scan. The aggregator would also need a timer while idle: today it waits with a timeout **only** while updates are pending | [requirements §11](requirements.md#11-optional-extensions-where-they-plug-in) |
| Async consumers, backpressure | **Done:** blocking ingest pushes back on the sources; ordered conflation and slow-client drop on output | §6 |
| Benchmarking | **Not done.** `recv_ns` travels with each update, so the publisher can histogram latency; unpaced sources can drive throughput | requirements §11 |
| Logging and monitoring | **Partly:** `Stats` printed at shutdown (FR-13), the book log (FR-17). No live metrics | `src/core/stats.cpp`, `src/core/book_log.cpp` |

## 11. Limitations and known gaps

[requirements §12](requirements.md#12-out-of-scope-and-known-limitations) lists the scope limits: no TLS or authentication, localhost only, Linux only, no persistence, no `UNSUBSCRIBE`, string ids that allocate, prices as `double`. Beyond those, these are still open (from the [review log](../ai-usage/review-log.md)):
- **Performance is unmeasured** (NFR-5), and §5 shows the 1 ms publisher poll probably breaks the latency target.
- **No stale-quote expiry:** a source that goes silent keeps its last quote in the best forever.
- **One `send` per line per subscriber, and a scan of every client per update** (§4). Fine for a handful of clients.
- **`slow_clients` also counts a client that has left**, if a failed send notices it before EOF does.
- **Stop latency up to `1 s / rate`** with `--rate`, because the per-line sleep is not interrupted.
- **The shutdown flush waits without limit** if the publisher has already stopped. The shutdown order (requirements §7) prevents that.
- **Preconditions not enforced at run time:** `pop_batch(max = 0)` (an `assert`), a timeout that would overflow, one producer and one consumer on the ring, and `stop()` from two threads at once. Only the engine calls these, and it calls them correctly.
- ~~**Most demo books are crossed:** each source's bid is drawn within ±0.1 % of the base price, but the spread is 0.01 %, so one source's bid is often above another's offer. That is valid (V-5) but unrealistic. A narrower offset fixes it.~~ Fixed after submission (DD-29): the offset is now ±0.01 % and the spread 0.03 %, so the simulated books are never crossed. `--crossed-pct N` (DD-30) brings crossed books back on demand; N is a per-line chance, so the share of crossed books is higher (about 2–3% at N = 1 with three sources).
- **Two unexplained intermittent failures** in the M8 mutation runs (2 of 10 and 1 of 9). They have not been reproduced since ([requirements §6.6.5](requirements.md#665-mutation-check-results)).
- **Mutations not caught:** the `closed()`-after-drain race and the timestamp guard (§9).
- **Found in the self-review (M10) and not fixed** ([review-summary.md](review-summary.md)): `Signals.*` can fail under heavy CPU load because it may signal before any quote is accepted (a test bug, and the probable cause of the M8 intermittent failures above); a half-closed client is dropped; the publisher spins if `accept` hits the fd limit; subscriptions per client are not capped. None is blocking.

## 12. Production evolution

| Need | Change | What stays |
|---|---|---|
| Real feeds | Replace the generator inside `FeedHandler` with a socket or vendor API reader. A binary fixed-size frame instead of text | Parser interface, validation, everything downstream |
| Latency | An `eventfd` wake-up for the ring (§5); `TCP_NODELAY` on client sockets; fixed-size ids instead of `std::string`; fixed-point prices. The full list: [review-summary.md §6](review-summary.md#6-latency-points-not-implemented) | The pipeline shape |
| Throughput | Shard instruments by hash over K aggregators, each with its own queues; batch the lines of one drain per client; an instrument → subscribers index | `QuoteBook`, `PendingPublishQueue` |
| Stale quotes | Injected clock + TTL (§10) | `QuoteBook` API |
| Consumers | Per-client conflation instead of disconnect; credit-based flow control; `UNSUBSCRIBE`; TLS and authentication | Protocol commands |
| Operations | A metrics endpoint for `Stats` separate from the client protocol; a logger interface; a latency histogram from `recv_ns` | `core` stays free of I/O |
| Recovery | Snapshot the view or rebuild it from the feeds on restart | — |
