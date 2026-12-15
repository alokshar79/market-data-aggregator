# Self-review summary (M10)

This is a review of the whole codebase at tag `m9`, written as a peer review of another engineer's change (brief §9–§10). It covers what was checked, every finding with its classification and the recommended action, and the latency points. **Status: this is the review as reported. No fixes were applied** (decided in review, #113): the findings to fix are listed as next steps in the [README](../README.md#submission-status). The decision on each finding is in [ai-usage/review-log.md](../ai-usage/review-log.md#m10-self-review), the latency points in DD-27.

**Verdict: approve with changes.** No blocking issue was found. 15 findings: 4 recommended to fix, 3 to defer and document, 8 rejected with reasons. Separately, 12 latency points were raised, with no code to reduce latency (§5).

**Severity scale** (agreed before the review, #108–#109):
- **Blocking:** incorrect behaviour, data loss, a race or undefined behaviour, a resource leak, or a broken FR/NFR or CLAUDE.md rule.
- **Non-blocking:** performance, robustness under unlikely conditions, documentation, tests, nits.

---

## 1. What was checked

| Check | Result |
|---|---|
| `debug`, `release`, `asan` (with UBSan) presets, 392 tests each | Pass, except one test that failed once under `release` with `-j12` (finding A1, a test bug) |
| `tsan` preset, whole suite repeated 3 times | Pass, no sanitizer reports |
| Clang build (`-Werror`) | Pass, no warnings |
| `clang-format --dry-run --Werror` on every `.cpp`/`.hpp` | Clean |
| `clang-tidy` on every `.cpp` (`src`, `apps`, `tests`) | No warnings |
| `/code-review` at medium effort over `include`, `src`, `apps`, `tests` and CMake | 9 findings, each verified against the code below |
| A fresh read of the concurrency code: `bounded_mpsc_queue.hpp`, `spsc_ring.hpp`, `aggregator.cpp`, `publisher.cpp`, `feed_handler.cpp`, `application.cpp`, `apps/mda_aggregator.cpp` | No defect found (§2) |
| The end-to-end latency path, from `FeedHandler::handle_line` to `send_line` | 12 points (§5) |
| The open items from M9 | §3 (A1–A4) |

## 2. Concurrency read: what was checked and why it holds

- **Memory orders.**
  - The ring's slot hand-over pairs a release store of `tail_` with the consumer's acquire load, and the mirror pair on `head_`.
  - `closed_` is stored with release after the last push and read with acquire **before** the final drain (requirements §6.2.2).
  - The publisher's stop flag uses release/acquire; the feed flags use sequentially consistent operations. `Stats` counters are relaxed and read only after the joins.
- **Wake-ups.** Every wait in `BoundedMpscQueue` uses a predicate re-checked under the mutex. A producer waits only while the queue is full, and the first pop from a full queue calls `notify_all`, so no producer can sleep through freed space. One consumer means `notify_one` on push is enough. `close()` wakes both sides.
- **Shutdown paths.**
  - Every `stop()` is idempotent and does nothing before `start()`.
  - `Application` declares its members in construction order, so destruction (including after a throwing constructor or a `start()` that throws partway) stops the feed handlers first and keeps the requirements §7 order.
  - `main` blocks SIGINT/SIGTERM before the `Application` exists, so every thread inherits the mask.
- **Exceptions.**
  - Start-up failures throw before any thread exists, and `main` exits 1.
  - An exception escaping a thread body ends the process through `std::terminate` (deliberate, DD-21 Q8).
  - `join()` in `stop()`/destructors can throw only for deadlock or a non-joinable thread, which the `joinable()` checks rule out.

## 3. Findings to fix (all non-blocking)

| # | Where | What is wrong | Failure scenario | Recommended fix |
|---|---|---|---|---|
| A1 | `tests/e2e/process_test.cpp` (`Signals.ExitsZeroAndPrintsStats`) | **Flaky test.** The test signals as soon as the publisher has replied to one command. Nothing guarantees a quote has been accepted by then, yet `counters_balance` requires `accepted != 0`. | With all 12 CPUs busy, the `Sigint`, `Sigterm` and `SigintUnderLoad` rows all failed with every counter at 0. The binary was correct (exit 0, counters balanced at zero). It also failed once in the `release` gate under `-j12`. | Before signalling, read until a `BBO,` line arrives (re-sending `SNAPSHOT` until one does), which proves at least one quote went the whole way. |
| A2 | requirements §6, "Why these choices" | Says a lock-free MPSC is "a drop-in later behind the same interface". design.md §6 says it is not. | A reader gets two contradicting claims. | Strike the sentence through and mark the new wording "changed in review": not a drop-in, because a lock-free MPSC would still need a blocking and wake-up mechanism. |
| A3 | requirements §11, stale-quote expiry | Says "the aggregator wakes on a timer (`pop_batch` with a timeout)". It waits with a timeout **only** while updates are pending (`src/engine/aggregator.cpp`). | A reader assumes expiry would already run on an idle feed. | Same convention: expiry *would need* an idle timer. |
| A4 | `src/engine/publisher.cpp` (the termination check after the drain) | The `closed()`-after-drain mutation is not caught by any test (requirements §6.5.6, 300 runs). | A future edit that reads `closed()` after the drain could lose the last updates at shutdown, and no test would notice. | Move the termination step into a small helper templated on the ring type, and test it with a scripted ring that pushes and closes just after it reports empty. That makes the race deterministic, and the mutation is then caught. About 20 lines, for testability. |

**About the M8 intermittent failures** (requirements §6.6.5): A1 is the **probable** cause. Those mutation runs ran the full suites under load, and every `Signals` row can fail this way. It is not proven, because the M8 script printed only "caught", never which test failed.

## 4. Findings to defer (document in design.md §11, no code change)

| # | Where | What is wrong | Failure scenario | Why defer |
|---|---|---|---|---|
| D1 | `src/engine/publisher.cpp`, `read_commands` (`recv` returns 0) | A client that half-closes is dropped, although it could still receive. | `printf 'SUBSCRIBE EURUSD\n' \| nc -N 127.0.0.1 9000` gets `OK` and the image, then is dropped and gets no updates. | The README's interactive `nc` does not half-close. A fix needs a client state "input finished, still subscribed" and a way to notice a full close without polling input, or dead clients would leak. |
| D2 | `src/engine/publisher.cpp`, `accept_new` and the `poll` call | If `accept4` fails with `EMFILE`/`ENFILE`, the pending connection keeps the listener readable, so `poll` returns at once on every pass. The same happens if `poll` itself keeps failing. | At the fd limit the publisher spins at 100% CPU. It keeps serving clients. | Happens only at the fd limit; localhost only (requirements §12). |
| D3 | `src/engine/publisher.cpp`, `handle` (`SUBSCRIBE`) | Subscriptions per client are not capped, and any valid id is accepted. | One client subscribing to millions of distinct ids grows the publisher's memory without bound. | No authentication and localhost only (requirements §12). |

## 5. Rejected findings

| # | Source | Claim | Why rejected |
|---|---|---|---|
| R1 | `/code-review` (rated "important") | The 1 ms publisher `poll` breaks NFR-5. | True, but already documented in design §5 and DD-26. It is a latency point (L1), not a defect: NFR-5 is a goal, measured only with the benchmark extension. |
| R2 | `/code-review` | `slow_clients` also counts a client that has left. | Already listed in design §11. The only test that checks it (`slow_clients 0` in the process test) uses a client that never subscribes, so it cannot hit it. |
| R3 | `/code-review` | `Aggregator::stop()` spins forever if nothing drains the ring. | Documented in design §11; the requirements §7 order prevents it. The tool also cited a line that does not exist (428 in a 74-line file). The loop is the shutdown flush in `src/engine/aggregator.cpp`. |
| R4 | `/code-review` | `--book-log --help` prints the usage text instead of using `--help` as a path. | Real but contrived, and printing the usage text is the safe outcome. |
| R5 | `/code-review` | `--sources SPOOF` exits 1, not 2. | Deliberate: design §8 lists "a source the generator rejects" as a start-up failure (exit 1). |
| R6 | `/code-review` | A huge timeout overflows `now() + timeout` in `push_for`/`pop_batch_for`. | A documented precondition (design §11). The engine passes only 1 ms and 100 ms. |
| R7 | own read | `join()` throwing inside `stop()` or a destructor. | It throws only for deadlock or a non-joinable thread, both ruled out. |
| R8 | own read | An exception in a thread body calls `std::terminate`. | Deliberate (DD-21 Q8): the books may be half-updated, so failing fast is the honest outcome. |

## 6. Latency points (not implemented)

No code was written to reduce latency. NFR-5 stays **unmeasured**. DD-27 records the recommendation for each point. ~~These points go into a new design.md section, "Latency improvements (not implemented)".~~ **Changed in review (#113):** this section is the record; design.md §5 and §12 link here.

| # | Cause in the code | Expected gain | Cost or risk | Measure first? | Recommendation |
|---|---|---|---|---|---|
| L1 | The publisher's 1 ms `poll` (`Publisher::kPollInterval`): the ring has no descriptor, so a push does not wake the publisher (design §5, DD-26) | Removes 0–1 ms per update (about 0.5 ms on average). The largest point | An `eventfd` write when a push makes the ring non-empty (one syscall per burst). The empty→non-empty handshake must not lose a wake-up | No | **Do first** |
| L2 | **No `TCP_NODELAY` on accepted client sockets** (`accept_client` in `src/net/tcp.cpp`). New in this review | Nagle's algorithm can hold a small BBO line while the previous one is unacknowledged; with the client's delayed ACK that can reach about 40 ms | One `setsockopt` per client; more small packets | No | **Do, with L1** |
| L3 | The aggregator's 1 ms flush timeout (`Aggregator::kFlushInterval`) | Up to 1 ms, only when the ring is full | The publisher would have to signal free space back to the aggregator | Yes | Leave: a full ring already means overload |
| L4 | `std::string` ids in `Quote` and `BestQuoteUpdate` (`include/mda/core/quote.hpp`), copied again into the pending queue | About zero today (demo ids fit the small-string buffer); an allocation per id longer than 15 characters | Fixed 32-byte ids or interned instrument indices change APIs throughout | Yes | Later |
| L5 | `format_bbo` and the `latest_` cache update run for every update, even with no subscribers (`Publisher::drain_ring`) | Hundreds of nanoseconds per update | Lazy formatting must keep `SNAPSHOT` correct | Yes | Later |
| L6 | One `send` per subscriber and a scan of every client per update (`Publisher::drain_ring`) | Grows with the number of clients | An instrument → subscribers index; batch each client's lines per drain (`writev`) | Yes, with many clients | When client counts grow |
| L7 | The mutex on the ingest queue, shared by N feed threads (`BoundedMpscQueue::push_impl`) | Only under contention | N SPSC rings (one per feed) rather than a lock-free MPSC | Yes | Measure first |
| L8 | `notify_one` on every push | Small: glibc avoids the futex call when nobody waits | Notify only when the consumer is waiting | Yes | Probably not worth it |
| L9 | Kernel timer slack on the `poll` wake-up | About 50 µs per wake-up | `prctl(PR_SET_TIMERSLACK)` | No | Only as a stopgap if L1 is not done |
| L10 | Thread placement and scheduling | Less scheduler jitter | Pinning and busy-polling burn dedicated cores | Yes | Production only |
| L11 | Book-log I/O on the aggregator thread (`--book-log`) | Large when enabled | Already off by default | — | None: debug aid only |
| L12 | Two clock reads per line in the feed handler | About 40 ns | — | — | None: checked, negligible |

## 7. Open uncertainties

- A1 as the cause of the M8 intermittent failures is probable, not proven (§3).
- L2's 40 ms figure is the usual Linux delayed-ACK interaction; it was not measured here.
- `/code-review` cited one wrong line number (R3). Every tool finding was checked against the code before being classified.
