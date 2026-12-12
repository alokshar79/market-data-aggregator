# Market Data Aggregator: Requirements and Runtime Model

Status: **draft for review** · Scope: C++17, Linux (POSIX sockets), no third-party runtime dependencies (GoogleTest is used for tests only).

This document says *what* the system must do and *how it runs*: threads, queues, protocols and the path of one tick. `design.md` (M6) will cover the rationale and the alternatives in more depth.

---

## 1. Goal and shape

The application is modelled on a real market-data aggregator:

```
 feed sources ──TCP──► Feed handlers ──► [MPSC ingest queue] ──► Aggregator ──► [SPSC publish queue] ──► Publisher ──TCP──► downstream clients
 (simulator)           (1 thread/src)     bounded, blocking      (1 thread)      bounded, lock-free      (1 thread)          (nc, tests, file)
```

- **Feed sources** play the role of vendor feeds (in production, e.g. RFA over the network). Here a **feed simulator** process serves synthetic quotes over loopback TCP.
- **Feed handlers** each own one source connection. They receive, frame, parse and validate updates, then enqueue them.
- The **aggregator** is the only owner of all quote state. It keeps the latest quote per (source, instrument), works out the best bid and offer per instrument, and emits changes.
- The **publisher** keeps the latest aggregated view and serves it to external clients over TCP (request/response and streaming). It can also write the view to a file.

```mermaid
flowchart LR
  subgraph SIM["mda_feed_sim (separate process)"]
    S1[source A :7001]
    S2[source B :7002]
    S3[source C :7003]
  end
  subgraph APP["mda_aggregator (process)"]
    direction LR
    FH1[FeedHandler A<br/>thread]
    FH2[FeedHandler B<br/>thread]
    FH3[FeedHandler C<br/>thread]
    MQ[["MPSC ingest queue<br/>bounded · mutex+condvar"]]
    AG[Aggregator<br/>thread<br/>owns QuoteBooks]
    SQ[["SPSC publish queue<br/>bounded · lock-free ring"]]
    PB[Publisher<br/>thread<br/>poll loop]
    MAIN[main thread<br/>config · signals · lifecycle]
  end
  C1[client: SNAPSHOT / GET]
  C2[client: SUBSCRIBE]
  F[(snapshot file)]
  S1 -- TCP lines --> FH1
  S2 -- TCP lines --> FH2
  S3 -- TCP lines --> FH3
  FH1 & FH2 & FH3 --> MQ --> AG --> SQ --> PB
  PB -- TCP :9000 --> C1
  PB -- TCP :9000 --> C2
  PB -. optional .-> F
```

---

## 2. Functional requirements

### 2.1 Ingestion
| ID | Requirement |
|---|---|
| FR-1 | The app connects to **N configurable sources**, each a `host:port` with an expected source id. Each source has its own feed-handler thread. |
| FR-2 | Each update carries **source id, instrument id, bid, offer, timestamp** (see the feed protocol in §5.1). |
| FR-3 | If a connection fails or drops, the feed handler retries with bounded backoff until shutdown. The other sources keep running. |
| FR-4 | A feed handler applies stateless validation (§2.2) before enqueueing. Invalid updates are counted and dropped, and never reach the aggregator. |

### 2.2 Validation rules
Stateless rules, checked in the feed handler (runs in parallel, close to the source):

| Rule | Reject when |
|---|---|
| V-1 format | The line has the wrong number of fields, or a number fails to parse (including trailing garbage). |
| V-2 ids | The source or instrument id is empty, longer than 32 characters, or contains characters outside `[A-Za-z0-9._-]`. |
| V-3 source match | The update's source id differs from the id configured for this connection (stops one source from spoofing another). |
| V-4 prices | Bid or offer is NaN, infinite or ≤ 0. |
| V-5 crossed | bid > offer. A **locked** quote (bid == offer) is accepted. |
| V-6 timestamp | The timestamp is ≤ 0. |

Stateful rules, checked in the aggregator (they need the stored state):

| Rule | Behaviour |
|---|---|
| V-7 out-of-order | An update older than the stored quote for the same (source, instrument) is dropped and counted. An equal timestamp replaces the stored quote (last arrival wins). *This is the optional extension; the hook is the timestamp check in `QuoteBook::apply`.* |

**Assumption:** the aggregated book may be **crossed across sources** (best bid from A > best offer from B). That is valid market information: it is published as-is and flagged `crossed=1`.

### 2.3 Aggregation
| ID | Requirement |
|---|---|
| FR-5 | Keep the **latest valid quote per (source, instrument)**. A new valid quote replaces the old one. |
| FR-6 | **Best bid** = highest bid across sources for the instrument. **Best offer** = lowest offer. Each records which source it came from. Ties go to the earliest timestamp, then to the smaller source id (deterministic). |
| FR-7 | An aggregated update is emitted **only when** the best bid or offer (price or source) for an instrument changes. |
| FR-8 | Instruments are created when their first valid update arrives. Nothing has to be configured in advance. |

### 2.4 Publication and external access
| ID | Requirement |
|---|---|
| FR-9 | The publisher listens on a configurable TCP port (default 9000) and supports several clients at once. |
| FR-10 | `SNAPSHOT` returns the latest aggregated view for all instruments. `GET <instrument>` returns one instrument (or `ERR unknown`). |
| FR-11 | `SUBSCRIBE` sends a snapshot and then streams every aggregated update. A **slow subscriber** whose output buffer goes over its limit (default 1 MiB) is disconnected; it must never slow down the aggregator. |
| FR-12 | *(Optional)* `--snapshot-file <path>` writes the full view every *T* ms, atomically (write to a temp file, then rename). |
| FR-13 | Counters (accepted, rejected per rule, stale, queue-full waits, conflated publishes, clients) are available through a `STATS` command. |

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
| **FeedHandler** | 1 per source | its socket, receive buffer, line parser | `poll()` on the socket (100 ms timeout so the stop flag is checked); `push()` when the ingest queue is full | It sees the stop flag, or main calls `shutdown(fd)` |
| **Aggregator** | 1 | every `QuoteBook` (single owner, **no locks**), the dirty set, the sequence counter | `pop_batch()` while the ingest queue is empty | The ingest queue is **closed and drained** |
| **Publisher** | 1 | the listening socket, client sockets, output buffers, the latest-view cache | `poll()` on its sockets (1 ms timeout, then drains the SPSC queue) | The aggregator has finished, the SPSC queue is empty, and the final flush is done |
| *(sim process)* | 1 per source | its listening socket | `accept`, send pacing | SIGINT |

**Signals:** main blocks SIGINT/SIGTERM **before** starting any thread, so every thread inherits the mask and only main receives the signal, through `sigwait`. No async signal handlers are needed.

**Ownership:** `Application` (on main's stack) owns the queues and the components. Components hold references to queues that outlive them, and destruction runs in the reverse order of construction. Each thread is a `std::thread` member that is joined in `stop()` or in the destructor, whichever comes first.

---

## 5. Protocols

### 5.1 Feed protocol (simulator → feed handler)
ASCII lines ending in `\n`, comma-separated:

```
<source_id>,<instrument_id>,<bid>,<offer>,<timestamp_ns>\n
e.g.  SRC_A,EURUSD,1.08412,1.08419,1796993406428000000
```
- `timestamp_ns` is the source's event time in nanoseconds since the epoch (int64).
- Lines longer than 256 bytes are rejected and discarded up to the next `\n` (counts as V-1).
- A text protocol is easy to debug (`nc localhost 7001`). A binary fixed-size frame is the documented production alternative.

### 5.2 Publisher protocol (client ↔ publisher)
The client sends one command per line. Responses are lines.

```
> SNAPSHOT            < BBO,<seq>,<instr>,<bid>,<bid_src>,<offer>,<offer_src>,<crossed>,<ts_ns>  (one per instrument)
                      < END
> GET EURUSD          < BBO,...   |  ERR unknown
> SUBSCRIBE           < BBO,... (snapshot) < END < BBO,... (stream, until disconnect)
> STATS               < STAT,<name>,<value> ... < END
```
`seq` is the aggregator's sequence number for each update. It increases monotonically, so a subscriber can detect gaps caused by conflation.

---

## 6. Queues

| | **Ingest queue** | **Publish queue** |
|---|---|---|
| Type | MPSC, bounded | SPSC, bounded |
| Producers → consumer | N feed handlers → aggregator | aggregator → publisher |
| Element | `Quote { source, instrument, bid, offer, ts_ns, recv_ns }` | `BestQuoteUpdate { seq, instrument, bid, bid_src, offer, offer_src, crossed, ts_ns, recv_ns }` |
| Capacity (default) | 65 536 | 16 384 (power of two) |
| Implementation | `std::deque`/ring + `std::mutex` + 2 `std::condition_variable`s. Simple and obviously correct; contention is low at the target rates. | Lock-free ring buffer: `std::atomic<size_t>` head and tail, acquire/release ordering, cache-line-padded indices. |
| **When full** | The producer **blocks** (`push` waits on `not_full`). The feed handler stops reading its socket, the kernel TCP buffer fills, and **backpressure flows to the source**, as with a real feed. | The aggregator **never blocks**. `try_push` fails, so the instrument is added to the aggregator's **dirty set**. After the next pop the aggregator re-sends only the *latest* state of dirty instruments (**conflation**). Consumers lose intermediate values, never the latest one. |
| When empty | The consumer waits on `not_empty`. `pop_batch(max=512)` drains several updates per wake-up. | The publisher sees nothing on its 1 ms poll tick and services its sockets. |
| Close / shutdown | `close()`: later pushes fail, and `pop_batch` returns the remaining items and then signals *closed*. | The aggregator sets `done` (atomic, release) after its last push. The publisher exits when it sees `done` and an empty ring. |

**Why these choices:**
- **Ingest is mutex-based:** a lock-free MPSC queue is hard to get right. The mutex queue is easy to review, and batch-popping spreads the lock cost over many updates. A lock-free MPSC is a drop-in later behind the same interface.
- **SPSC is lock-free:** with one producer and one consumer the algorithm is small and well understood, and it keeps the aggregator's output path free of syscalls.
- **Different full policies:** blocking on input preserves every update and pushes back on the source. On output, freshness matters more than completeness, so we conflate instead of stalling the aggregator.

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
  M->>FH: set stop flag, shutdown(fd)
  FH-->>M: threads exit (join)
  M->>IQ: close()
  AG->>IQ: pop_batch drains remainder → closed
  AG->>PQ: push final dirty instruments
  AG-->>M: set done, thread exits (join)
  PB->>PQ: drain until done && empty
  PB->>PB: flush client buffers, write final snapshot file, close sockets
  PB-->>M: thread exits (join)
  M->>M: print final stats, return 0
```
The order is upstream to downstream, so nothing accepted is lost and no thread waits on a queue that will never be fed again.

---

## 8. One tick, end to end

```mermaid
sequenceDiagram
  autonumber
  participant SIM as Feed simulator (SRC_B)
  participant FH as FeedHandler B thread
  participant IQ as Ingest MPSC queue
  participant AG as Aggregator thread
  participant PQ as Publish SPSC queue
  participant PB as Publisher thread
  participant CL as Subscribed client

  SIM->>FH: TCP "SRC_B,EURUSD,1.0842,1.0845,T0\n"
  Note over FH: poll() readable → recv() into buffer<br/>stamp recv_ns = T1
  FH->>FH: frame line, parse fields (V-1)
  FH->>FH: validate V-2…V-6
  alt invalid
    FH->>FH: ++rejected[rule], drop
  else valid
    FH->>IQ: push(Quote) — blocks if full (backpressure to TCP)
  end
  IQ-->>AG: pop_batch() wakes (not_empty)
  AG->>AG: book = books[EURUSD] (create if new)
  AG->>AG: V-7: ts ≥ stored ts for SRC_B? else drop
  AG->>AG: store quote[SRC_B], recompute best bid/offer in O(sources)
  alt best bid/offer unchanged
    AG->>AG: done (nothing emitted)
  else best changed
    AG->>AG: ++seq, build BestQuoteUpdate
    AG->>PQ: try_push(update)
    alt ring full
      AG->>AG: dirty.insert(EURUSD) — re-sent later as latest state
    end
  end
  PQ-->>PB: poll tick drains ring
  PB->>PB: cache[EURUSD] = update
  PB->>CL: append "BBO,seq,EURUSD,..." to each subscriber buffer, send()
  Note over PB,CL: slow client over buffer limit → disconnect (FR-11)
```

**Worked example.** Book state for EURUSD before the tick: A 1.0841/1.0846, C 1.0840/1.0844, so the best bid is 1.0841 (A) and the best offer 1.0844 (C). Tick B 1.0842/1.0845 arrives. The new best bid is **1.0842 (B)**; the best offer is unchanged at 1.0844 (C). The best changed, so one `BestQuoteUpdate` is emitted with seq+1.

---

## 9. Components and testability

| Component | Kind | Test approach |
|---|---|---|
| `Quote`, `BestQuoteUpdate` | value types | n/a |
| `LineParser`, `validate()` | pure functions | table-driven unit tests (every rule, every boundary) |
| `QuoteBook` | single-threaded class | unit tests: replace, best across sources, ties, crossed flag, out-of-order |
| `BoundedMpscQueue<T>` | template | unit tests plus multi-producer stress under TSAN (close/drain semantics, blocking when full) |
| `SpscRing<T>` | template | unit tests plus 1×1 stress under TSAN (ordering, wrap-around, full/empty) |
| `Aggregator` | thread plus core | tests drive its `process(batch)` core directly with no threads; one threaded test with the real queues |
| `FeedHandler` | thread plus socket | integration test against an in-test TCP server (socketpair or loopback) |
| `Publisher` | thread plus sockets | integration test: connect, `SNAPSHOT`/`GET`/`SUBSCRIBE`, slow-client disconnect |
| `FeedSimulator` | library plus `mda_feed_sim` binary | seeded random walk, configurable rate/instruments/invalid-ratio; used by the end-to-end test |
| `Application` | wiring | end-to-end: start the simulator and the app, subscribe, send SIGINT, check exit 0 and the final view |

---

## 10. Configuration (CLI)
```
mda_feed_sim  --sources SRC_A:7001,SRC_B:7002,SRC_C:7003 --instruments EURUSD,GBPUSD,USDJPY
              --rate 1000 --invalid-ratio 0.01 --seed 42
mda_aggregator --source SRC_A=127.0.0.1:7001 --source SRC_B=127.0.0.1:7002 ...
              --listen 9000 [--snapshot-file view.csv --snapshot-ms 1000]
              [--ingest-capacity 65536] [--publish-capacity 16384]
```

---

## 11. Optional extensions: where they plug in
| Extension | Hook |
|---|---|
| Out-of-order updates | V-7 in `QuoteBook::apply` (planned as part of the core). |
| Stale quote expiry | An injected `IClock`, plus a TTL check when the aggregator computes the best price. The aggregator wakes on a timer (`pop_batch` with a timeout) so expiry still happens when no updates arrive. |
| Async consumers / backpressure | Already structural: SPSC conflation and slow-client disconnect. Next steps: per-client conflation, credit-based flow control. |
| Benchmarking | `recv_ns` is carried end to end, so the publisher can histogram latency. A `bench/` target drives the simulator at full speed. |
| Logging / monitoring | `Stats` counters exposed through `STATS`. A logger interface can be added without touching the core. |
| Scaling | Shard instruments by hash across K aggregator threads, each with its own MPSC and SPSC queues. The `QuoteBook` code doesn't change. |

---

## 12. Out of scope and known limitations
- No authentication or TLS. Localhost only.
- No persistence or recovery: the view is rebuilt from the feeds after a restart.
- Prices are `double`: we only compare them, never do arithmetic on them. Fixed-point ticks are the production alternative.
- Linux only (POSIX sockets, `poll`, `sigwait`).
- Strings in queue elements allocate memory. Fixed-size ids are a later optimisation.

## 13. Effect on the time budget
Real TCP transports in both directions add about 2–2.5 hours compared with the roadmap's in-process design, so the total moves to about 10–11 hours. To stay near budget: the core comes first (M2–M4 need no sockets), the snapshot file (FR-12) and `STATS` (FR-13) are dropped first if time runs short, and the roadmap milestones will be re-sequenced once this document is approved.

## 14. Open questions for review
1. Is the cross-source crossed-book behaviour acceptable (publish and flag rather than suppress)?
2. On equal timestamps from the same source, should the last arrival win (current proposal) or should the update be rejected?
3. Is conflation acceptable for `SUBSCRIBE` clients, or must every change be delivered (which would need per-client queues)?
