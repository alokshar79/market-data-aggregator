# Review log

How I reviewed the AI's output at each milestone, and what I accepted, changed or rejected.

Each entry has the same headings: **What the AI produced** · **How I checked it** · **Changes or rejections, and why** · **Open concerns**.

---

## M0 — Planning and AI-usage set-up

**What the AI produced:** the roadmap ([docs/roadmap.md](../docs/roadmap.md)), the AI-usage README, the prompt log, this review log and `.gitignore`.

**How I checked it:**
- Compared the roadmap against every section of the brief (Sections 2–11).
- Checked that every AI-usage item in Section 7 has a matching file.

**Changes or rejections, and why:**
- Chose C++17 instead of the AI's C++20 recommendation.
- Put off the optional extensions, but required the design to leave clear extension points for them.
- The transcript-export script was not created because the AI tool's safety system stopped it. Transcripts are exported with `/export` instead and checked by hand.

### Design change: the runtime architecture (prompt #5)

| | AI's original proposal (roadmap §2) | My decision |
|---|---|---|
| Ingestion | Simulated source threads inside the app call `Aggregator::onUpdate()` directly | **Feed-handler threads** read from an external feed over **loopback TCP**, from a separate simulator process, much as a real aggregator reads vendor feeds (e.g. RFA) |
| Hand-off | No queue. Per-instrument `std::mutex` plus a `shared_mutex` on the instrument map | **Bounded MPSC ingest queue** from the feed handlers to the aggregator |
| Aggregation | Runs on the caller's thread, protected by locks | **One aggregator thread** that owns all the state and needs no locks (aggregation is light work) |
| Output | Consumers pull copies, plus a synchronous listener hook | **SPSC publish queue** to a **publisher thread** that serves `SNAPSHOT`/`GET`/`SUBSCRIBE` over TCP (and optionally writes a file), so the data can be requested from outside the application |

**Why:** the system should look like a real aggregator, and the queues and backpressure should be explicit parts of the design, not seams left for later.
**AI input I accepted:** TCP rather than shared memory. Shared memory would need a lock-free ring between processes plus cleanup when a process crashes, which is more risk for little gain at this size. Also accepted: different full-queue policies. The ingest queue blocks when full, so backpressure reaches the source through TCP. The publish queue conflates instead of blocking, so the aggregator never stalls.
**Cost:** about 2–2.5 extra hours (requirements §13). The roadmap is to be rewritten after my review of the requirements.

**Open concerns:** resolved in the review below. Note that the output row above describes the first draft; the client commands were narrowed in that review (DD-9).

### Review of docs/requirements.md (prompt #10)

**What I checked:** every functional requirement against how real market-data distribution works; the client protocol; the test list; the open questions.

**Changes I required:**
- Remove the all-instrument `SNAPSHOT`/`GET` (FR-10) and the snapshot file (FR-12). Clients get only `SUBSCRIBE <instrument>` and `SNAPSHOT <instrument>`.
- Add an MPSC unit test for blocking when empty.
- Conflated data must be **published in order once the queue has space**. The draft's unordered "dirty set" did not guarantee that.

**Accepted as proposed:** the crossed-book flag; last value wins on equal timestamps; conflation rather than per-client queues.

**AI refinements I accepted while it applied my comments:** per-instrument `seq`; conflation replaces the value in place and keeps its FIFO slot (to avoid starvation); FR-13 counters moved to shutdown output.

---

## M1: Build skeleton

**What the AI produced:** CMake project (`mda_core`, two placeholder apps, `mda_tests`), presets (debug, release, asan, tsan), warnings-as-errors through an interface target, a sanitizer option, a toolchain probe for `std::from_chars` with doubles, GoogleTest 1.15.2 pinned by SHA-256, `.clang-format`/`.clang-tidy`, the README and the time log.

**How I checked it:** the AI built and ran the tests with all four presets and with Clang, ran clang-format and clang-tidy, and ran both placeholder apps. I reviewed the summary and the files before approving the commit.

**Changes during the milestone (made by the AI itself):**
- The version string was hard-coded in the code as well as in CMake. Changed it to come from `PROJECT_VERSION`.
- The `tsan` preset was labelled "Debug" but builds with optimisation (RelWithDebInfo). Fixed the label.
- clang-format reflowed two one-line function bodies.

**Open concerns:** the smoke test compares against the literal "0.1.0", so it will need updating whenever the version changes. That is acceptable for a placeholder test.

---

## M2: Domain types, line parser, validation

**What the AI produced:**
- `include/mda/core/quote.hpp` (`Quote`, `BestQuoteUpdate`).
- `parser.hpp/.cpp`: `parse_quote_line` (V-1), plus `detail::parse_int64` and `detail::parse_double`.
  - The first version also had a `strtod` fallback, made to behave like `from_chars`. It was removed at my request (prompt #21, DD-14).
- `validation.hpp/.cpp`: `RejectReason`, `to_string`, and `validate(quote, expected_source)`, which checks V-2 to V-6 in order.
- 114 table-driven tests in `tests/unit/core/`.

**How it was checked:**
- **Plan approved first.** The plan (files, interfaces, test list) was approved before any code was written (prompts #19–#20, DD-13).
- **Toolchain probe.** Before writing the parser, the AI probed how `from_chars` and `strtod` behave on edge inputs on this toolchain. It found two differences: subnormal values and `ERANGE`, and whitespace and hex. The `strtod` path was made to match.
- **Builds and tests.** debug, asan and tsan presets and a Clang build: 113 tests, no warnings.
  - Before the fallback was removed, a strtod-only build also passed.
  - After removal, configuring with the probe forced off was checked to fail with the new message.
- **Static checks.** clang-format and clang-tidy are clean on the new files.

**Changes during the milestone (made by the AI itself):**
- **clang-format** reflowed comments and the one-line `operator<<` helpers.
- **clang-tidy fixes:**
  - `RejectReason` now uses `std::uint8_t` as its base type.
  - The id check uses `std::all_of`.
  - The tests no longer use unchecked optional access.
  - A complex test body was split into an `AssertionResult` helper.
  - A C array in a test became a `std::string_view`.
- **clang-tidy false positives, suppressed with a stated reason:**
  - `from_chars(field.data(), end)`: an explicit end pointer is passed, so the data need not be null-terminated.

**Open concerns:**
- Ids are copied into `std::string`, which allocates per quote (requirements §12, a known limitation).

**Changes I required:**
- Use only the `std::from_chars` API (prompt #21). The `strtod` fallback, its tests and the `MDA_HAVE_FLOAT_FROM_CHARS` compile definition were removed. `cmake/ToolchainChecks.cmake` now stops configuration with a clear message when floating-point `from_chars` is missing (DD-14).

**My review:** I reviewed the full diff side by side in VS Code (prompts #22–#23) and approved the commit (prompt #24). My only change was the `from_chars`-only decision above.

## M3: QuoteBook and PendingPublishQueue

**What the AI produced:**
- `include/mda/core/quote_book.hpp` and `src/core/quote_book.cpp`:
  - `ApplyStatus` and `ApplyResult`;
  - `QuoteBook` (one instrument): latest quote per source, best bid/offer, crossed flag, V-7, `seq`;
  - `QuoteBooks` (the instrument map, FR-8).
- `include/mda/core/pending_publish_queue.hpp` and `src/core/pending_publish_queue.cpp`: `push`, `flush(try_push)`, `publish(update, try_push)`. These cover requirements §6.1 rules 1–4. Rule 5 (the counter) is left to the caller.
- Doc comments in `quote.hpp` defining `BestQuoteUpdate::ts_ns` and `recv_ns` (DD-15).
- `docs/requirements.md`: FR-6 amended ("changed in review"), plus new entries in §12 and §14 (DD-16).
- Tests:
  - `tests/unit/core/quote_book_test.cpp`: 26 named scenario rows, plus 5 tests for `QuoteBooks` and `QuoteBook`.
  - `tests/unit/core/pending_publish_queue_test.cpp`: 14 tests with a fake ring.

**How it was checked:**
- **Plan approved first.** The AI wrote no code until I approved the plan (#27–#37). I took the four open questions one at a time, which led to DD-15, DD-16 and DD-17.
- **Builds and tests.** The debug, asan and tsan presets and a Clang build: 158 tests pass, with no warnings.
- **Mutation check.** The AI temporarily broke the code twice and restored it after each run.
  - With non-sticky ties (`>=`), 7 tie rows failed.
  - With old prices read after storing, 4 rows failed.
- **Static checks.** clang-format and clang-tidy are clean on the new files.

**Changes during the milestone (made by the AI itself):**
- **Bug fix in the first draft.** `QuoteBook::apply` read the old best prices after storing the new quote, so a price change by the current holder would have been missed. The AI found it while writing the code, before any test ran, and fixed it. A learning is recorded.
- **Build fix.** GCC's `-Wmissing-field-initializers` failed the first test build. The fix was a helper (`status_only`) and a `FakeRing` constructor.
- **Formatting.** clang-format reflowed the template declarations and a few test lines.

**Changes I required:**
- **FR-6 tie-break (#34, #35).** I overrode the AI's recommendation (per-side time at price, option D). Ties go to the source that already holds the best, and only a strictly better price takes it (DD-16).
- **Timestamps (#29, #30).** I asked for more explanation of option A and where `recv_ns` comes from, then chose A (DD-15).

**Changes I proposed and dropped:**
- **Simpler change condition (#38).** I proposed comparing only prices in `QuoteBook::apply`. The AI ran it as a temporary change and showed that one row fails: the best source changes at an unchanged price after the holder leaves, so the published source would be wrong. I kept the original condition, because `BestQuoteUpdate` publishes the sources (#39, DD-18).

**Open concerns:**
- **Sources on ties.** On a tie, the source named can differ between runs. The M8 end-to-end test must compare prices, not sources (requirements §12).
- **Contract checked only by tests.** The `try_push` contract (move only on success) is documented and tested with the fake ring. The M4 `SpscRing::try_push` must honour it.
- **Mismatched instrument.** `QuoteBook::apply` only `assert`s that the quote's instrument matches the book. `QuoteBooks` always routes correctly.

**My review:** I discussed each open question before approving the plan (#29–#36). I reviewed `QuoteBook::apply` and proposed simplifying its change condition (#38), then kept it after the AI showed the failing case (#39, DD-18). I approved the commit (#40).

## M4: Queues

**What the AI produced:**
- `docs/requirements.md` §6.2, written before any code at my request (#45): interfaces, pseudocode and a correctness argument for both queues, nine open questions (Q1–Q9) with recommendations, the test plan, and how blocking is shown without sleeps.
- `include/mda/queue/bounded_mpsc_queue.hpp`: `BoundedMpscQueue<T>` with `push`, `pop_batch`, `pop_batch_for`, `close`, `PopStatus`, and the wait counters `waiting_producers()` / `consumer_waiting()`.
- `include/mda/queue/spsc_ring.hpp`: `SpscRing<T>` with `try_push` (moves only on success), `try_pop`, `close`/`closed`. Free-running counters, cached opposite index, 64-byte padding.
- `src/CMakeLists.txt`: `mda_queue` INTERFACE library. `tests/CMakeLists.txt`: links it and adds the queue tests.
- Tests in `tests/unit/queue/`:
  - `thread_helpers.hpp`: `JoiningThread`, `spin_until`, `all_block_until_woken` / `blocks_until_woken`.
  - `bounded_mpsc_queue_test.cpp`: an 8-row scenario table, 2 contract tests, 8 blocking tests, and a 4 × 50 000 stress test.
  - `spsc_ring_test.cpp`: a 7-row capacity table, 3 full/empty tests, a 4-row wrap-around table, and 3 stress tests (1 000 000 `uint64_t`, 100 000 strings, termination after `close`).

**How it was checked:**
- **Design approved first.** I reviewed the pseudocode in §6.2 and accepted all nine recommendations (#46, DD-20).
- **Builds and tests.** debug, release, asan, tsan and a Clang build: 194 tests pass, with no warnings. The queue tests passed 20 repeated runs under tsan. The tsan stress tests take under 0.5 s each.
- **Mutation check.** The AI temporarily broke the code four times and restored it after each run:
  - `not_full_.notify_all` → `notify_one`: `OnePopBatchWakesAllBlockedProducers` and the stress test hang (caught by `ctest --timeout`).
  - A blocked producer ignores `close` (Q3 option b): `ProducerBlocksWhenFullWokenByClose` hangs.
  - Push accepted after close when there is space: 3 rows fail.
  - Ring `tail_` store release → relaxed: all 3 ring stress tests fail with a TSAN data-race report. The values themselves were still correct (x86).
- **Static checks.** clang-format and clang-tidy are clean.

**Changes during the milestone (made by the AI itself):**
- **Ring storage (Q5).** clang-tidy flags `std::unique_ptr<T[]>` as a C-style array. The AI used a `std::vector<T>` built once and never resized, and added a `static_assert` against `bool` (`std::vector<bool>` packs bits, so neighbouring slots would race). Recorded in §6.2.3 and DD-20.
- **Test structure.** The first draft failed clang-tidy's cognitive-complexity limit in 9 test bodies, as in M2. The AI moved threads, loops and checks into helpers that return `AssertionResult`, and split one ring test in two. One test (`CapacityOneAlternatesFullAndEmpty`) was folded into the wrap-around table (`Cap1Batch1`, which also checks that a full ring refuses a push).
- **Build fix.** GCC's `-Wunused-function` failed the first build: a `PopStatus` printer in the anonymous namespace was never found by ADL. Replaced by a `Batch` wrapper type with its own printer.
- **Smaller fixes.** `std::scoped_lock`, `std::uint8_t` enum bases, `JoiningThread` takes a `std::function` (bugprone-forwarding-reference-overload), and a test step helper renamed from `close` to `close_queue` to avoid confusion with POSIX `::close`.

**Changes I required:**
- **Design in the requirements first (#45).** I asked for pseudocode and design detail in the requirements doc before implementation.

**Open concerns:**
- **`max == 0` in `pop_batch`** is only `assert`ed. The aggregator always passes 512.
- **The wait counters are public** (Q7). M5 could use `waiting_producers()` for a backpressure stat; until then they are used only by the tests.
- **A timeout that would overflow** (`steady_clock::now() + timeout`, for example `nanoseconds::max()`) is not guarded. The aggregator uses 1 ms.
- **Single producer and single consumer are not enforced** at run time on the ring; they are documented and are the engine's responsibility (M5).

**My review:** before any code, I had the design written into requirements §6.2 (#45), reviewed the pseudocode and accepted all nine recommendations (#46, DD-20). I approved the commit (#47), including the Q5 change to `std::vector<T>`, without further comments.

## M5: Aggregator engine

**What the AI produced:**
- `docs/requirements.md` §6.3, written before any code at my request (#51): the class split and areas, `Stats` and how it is thread-safe, `AggregatorCore` and `Aggregator` interfaces, pseudocode for `process()`, `flush()`, the thread loop, shutdown and `stop()` with a correctness argument, eight open questions (Q1–Q8), and the test plan.
- `include/mda/core/stats.hpp`: `Counter` (relaxed atomic) and `Stats`, grouped by writer on separate cache lines.
- `include/mda/core/aggregator_core.hpp`: `AggregatorCore` (header-only): `process(batch, try_push)`, `flush(try_push)`, counters tallied per batch.
- `include/mda/engine/aggregator.hpp`, `src/engine/aggregator.cpp`: `Aggregator` with `start()`, `stop()`, the thread loop and the shutdown flush. New `mda_engine` library in `src/CMakeLists.txt`.
- Tests:
  - `tests/unit/core/aggregator_core_test.cpp`: a 10-row scenario table with a real `SpscRing` of capacity 1 or 2, including the §6.1 example with seqs 7/3/8; two scripted-ring tests.
  - `tests/unit/engine/aggregator_test.cpp`: a 4 producers × 20 000 quotes stress test through ingest capacity 64 and ring capacity 8; the 1 ms timeout flush; the flush before the ring closes; four lifecycle tests.
  - `tests/unit/thread_helpers.hpp` moved up from `tests/unit/queue/` and gained `spin_until_for`.

**How it was checked:**
- **Design approved first.** I reviewed §6.3 and accepted all eight recommendations (#52, DD-21).
- **Builds and tests.** debug, asan, tsan and a Clang build: 213 tests pass, with no warnings. The aggregator tests passed 200 repeated runs under debug and 100 under tsan.
- **Mutation check.** The AI temporarily broke the code seven times and restored it after each run. The results are in the table in requirements §6.3.5. Two of them changed the tests:
  - An update that skips the pending queue when the ring has space (overtaking) passed the whole scenario table. Only the threaded stress test caught it. With a real ring and one thread the ring cannot gain space during a batch: after the before-batch flush, anything still pending means the ring is full. The AI added a scripted ring whose `try_push` answers come from a list, and a test that now catches it deterministically.
  - Dropping the after-batch flush passed every test for the same reason. A second scripted test now catches it.
- **Static checks.** clang-format and clang-tidy are clean.

**Changes during the milestone (made by the AI itself):**
- **A test read a counter too early.** The first `TimeoutFlushesPendingWithoutNewQuotes` checked `published == 2` right after popping the second update and failed: the aggregator adds to the counter after its `try_push`, so a consumer can see an update before it is counted. The check moved to after `stop()` (the join gives happens-before). The earlier read after `consumer_waiting()` is safe and is commented: the counter add happens before the aggregator locks the queue mutex, and `consumer_waiting()` reads under that mutex.
- **clang-tidy.** `AggregatorCore` became explicitly non-copyable and non-movable (reference member). Two threaded test bodies were over the cognitive-complexity limit; they now use a `Rig` struct and helpers that return `AssertionResult`.
- **Scripted-ring tests** added after the mutation check (above).

**Changes I required:**
- **Design in the requirements first (#51)**, as in M4.

**Open concerns:**
- **The before-batch flush (rule 3a) cannot be observed** (Q6). The scripted test that "catches" its removal does so only because its script counts calls, so it pins the call sequence, not a behaviour.
- **The shutdown flush waits without a limit** (Q5). If the publisher has stopped, the aggregator never returns from `stop()`. The §7 order prevents that; M8's end-to-end test will exercise it.
- **`stop()` is not safe to call from two threads at once.** It is called from main (or the destructor) only. The test that calls it from a helper thread joins that thread before the destructor runs.
- **`Stats` mid-run reads** are only safe for conclusions that do not depend on other data, as the counter bug above showed. The M8 printout reads after the joins.

**My review:** before any code, I had the design written into requirements §6.3 (#51) and approved it with all eight recommendations (#52, DD-21). I approved the commit (#53), including the scripted-ring tests and the other changes listed above, without further comments.

## M6: Simulated sources and feed handler

**What the AI produced:**
- A first design in requirements §6.4 (#57): a simulator process connected over loopback TCP (`Fd`, TCP helpers, `LineFramer`, reconnect with backoff, `FeedSimulator`, `mda_feed_sim`), with twelve open questions. **I dropped it** (#60) because the brief allows sources simulated inside the application. At my request only a short note about it remains (#61, DD-22).
- A rewritten §6.4, approved with Q1–Q8 (#63), and a first implementation: `QuoteGenerator` (mean-reverting walk, eight generated invalid kinds), `BoundedMpscQueue::push_for`, a `Pacer` (1 ms ticks, no catch-up) and `FeedHandler` (per-tick `Tally`), with 262 passing tests and a mutation run.
- **I had that implementation simplified before committing** (#64–#65, DD-22): no pacing, prices as base ± a random offset, a fixed array of eight invalid lines, `Stats` updated per line. §6.4 was rewritten to match.
- Final code: `include/mda/sim/quote_generator.hpp`, `src/sim/quote_generator.cpp` (new `mda_sim` library); `push_for` in `include/mda/queue/bounded_mpsc_queue.hpp`; `include/mda/engine/feed_handler.hpp`, `src/engine/feed_handler.cpp`. `apps/mda_feed_sim.cpp` deleted.
- Tests: `tests/unit/sim/quote_generator_test.cpp` (same seed, tags checked against the real parser and validator over 100 000 lines, every invalid line occurs, prices within base ± 0.1%, ratio tolerance table, constructor table); `tests/unit/engine/feed_handler_test.cpp` (exact counts per rule against the tags, `recv_ns`, three sources, backpressure, blocked push surviving timeouts, stop while blocked and while running flat out, the §7 order, closed queue, lifecycle); five `push_for` tests.
- Documentation updates for DD-22 across the requirements, roadmap and README.

**How it was checked:**
- **Design approved first.** I questioned the TCP helpers (#58), dropped the TCP design (#60), answered four questions (#61), questioned the `Pacer` (#62), and approved the rewritten design (#63). After the first implementation I asked for it to be simplified (#64) and chose the variants (#65).
- **Builds and tests (simplified code).** debug, asan, tsan and a Clang build: 253 tests pass with no warnings. The feed-handler and `push_for` tests passed 50 repeated runs under debug and 20 under tsan.
- **Mutation check.** On the first implementation, thirteen mutations; two passed every planned test, and the AI added a test for each (drop on `push_for` timeout → `BlockedQuoteSurvivesPushTimeouts`; no mean reversion → a near-base price check). On the simplified code, thirteen mutations again: twelve caught, listed in requirements §6.4.6.
- **Static checks.** clang-format and clang-tidy are clean.

**Changes during the milestone (made by the AI itself):**
- clang-tidy: the optional is checked before use; a `NOLINTNEXTLINE` with its reason for the `push_for` retry (the call moves only on success); test bodies moved into `AssertionResult` helpers.
- Table rows got an `operator<<` with the row name, after ctest showed raw bytes as test names.
- The IDE had marked the new files intent-to-add in git's index. After the `Pacer` files were deleted, their entries were removed from the index (`git rm --cached`).

**Changes I required:**
- **Drop TCP ingestion and the simulator process (#60).** One seeded generator class, used by every source thread, pushing into the MPSC queue.
- **No large section for the dropped design (#61).** Only a short note that it was dropped for a simpler approach.
- **Simplify quote generation (#64–#65):** no pacing for now; prices as base ± a random offset; a fixed array of eight invalid strings, one sent at random; the simplest `Stats` updates.

**Open concerns:**
- **One sleep in the suite** (`BlockedQuoteSurvivesPushTimeouts`, 50 ms). It is not needed for correctness; it only gives a "drop on timeout" bug time to show. On a very slow machine the bug could go unnoticed, but the test cannot fail when the code is correct.
- **One mutation is not caught:** the guard that keeps timestamps strictly increasing (a stepping system clock cannot be produced without an injected clock).
- **No pacing:** every source runs flat out, so the ingest queue is usually full and the publish side will conflate heavily. M8 may want a rate again (a sleep per line) for a readable demo.
- **The publisher's TCP side is undecided** (M7, DD-22). CLAUDE.md still lists `net` as an area; it stays empty until M7 decides.
- **`stop()` is not safe to call from two threads at once**, as for the aggregator. The §7 order calls it from main only.

**My review:** I reviewed the first §6.4 and dropped its TCP design (#58, #60, #61), questioned the `Pacer` before approving the rewritten design (#62, #63), and had the first implementation simplified for reviewability (#64, #65). Reviewing the simplified code, I asked whether `stop()` or the queue's close comes first in `push_until_stopped` (#66). The AI explained that `stop()` always comes first in the §7 order, so the `kClosed` branch is a safety net, and at my request added a comment saying so. I approved the commit (#67).

## M7: Publisher

**What the AI produced:**
- Options for how consumers get the aggregated view (#71): (a) the TCP publisher as specified, (b1) in-process with callbacks, (b2) in-process with a bounded queue per subscriber, (c) (b2) plus a TCP adapter later. It recommended (b2). After my questions on how (b) would show which client receives what (#72) and on the simplest TCP version (#73), it revised its recommendation to a lean TCP publisher with no output buffers. I chose that (#74, DD-23).
- The design in requirements §6.5, with seven open questions and a planned mutation table (#74). I approved it, overriding Q7 to add a feed-handler rate now (#76).
- Code: `parse_command`, `format_bbo` (`include/mda/core/protocol.hpp`, `src/core/protocol.cpp`); `is_valid_id` made public (`validation.hpp`); a new `net` area and `mda_net` library (`include/mda/net/fd.hpp`, `include/mda/net/tcp.hpp`, `src/net/tcp.cpp`); `Publisher` (`include/mda/engine/publisher.hpp`, `src/engine/publisher.cpp`); `Stats::publication.slow_clients` and `received`; `FeedConfig::lines_per_second`.
- Tests: `tests/unit/core/protocol_test.cpp` (parser and formatter tables, prices read back exactly), `tests/unit/net/tcp_test.cpp` (`Fd`, port 0, port in use, accept, send, no SIGPIPE), `tests/unit/engine/publisher_test.cpp` (snapshot table; image then stream; subscribe before the instrument exists; subscribe twice; several clients; bad command; split and joined commands; too-long line; a client that left; slow client cut off while a fast one misses nothing; shutdown drain; stop with an open ring; lifecycle), the test client `tests/unit/test_client.hpp`, and `FeedHandlerTest.RateSpacesLinesOut`. 309 tests in total.

**How it was checked:**
- **Design first.** The options, then the design and its open questions, were reviewed before any code (#71–#76).
- **Builds and tests.** debug, asan, tsan and a Clang build: 309 tests pass with no warnings. The new tests passed 100 repeated runs under debug and 30 under tsan.
- **Mutation check.** 17 mutations, 15 caught (table in requirements §6.5.6). Two survive. The `closed()`-after-drain race was not caught in 300 runs: its window is a few instructions wide. Breaking on `closed()` without an empty drain is an equivalent mutation in this design. The run also showed that the planned split-command test did not catch a discarded input tail; the AI rewrote it to be deterministic, and it now catches it.
- **Static checks.** clang-format and clang-tidy are clean.

**Changes during the milestone (made by the AI itself):**
- Two tests sent their fence `SNAPSHOT` before the publisher had drained the updates, and failed. The AI fixed the tests (wait for `received`), not the publisher.
- `CommandsSplitAndJoined` made deterministic (see above); `TCP_NODELAY` in the test client.
- Test bodies moved into helpers for clang-tidy's complexity limit; `NOLINT`s with reasons for the POSIX socket casts.
- Clients are read before new ones are accepted in each loop pass (the pseudocode had the opposite order), so the `pollfd` array matches the client list by index.

**Changes I required:**
- **TCP, in its simplest form** (#74), after asking how in-process output would be seen (#72) and how simple TCP could be (#73).
- **A sleep per line to control the feed handlers' rate now** (#76), "so nc clients can survive", instead of deferring it to M8 as the AI recommended (Q7).

**Open concerns:**
- **One race mutation is not caught by any test** (`closed()` read after the drain). The rule is argued in §6.2.2, tested at the ring level in M4, and the code follows it.
- **`slow_clients` also counts a client that has gone away** if the publisher notices it through a failed send rather than through EOF.
- **One `send` per line per subscriber.** Fine for a handful of clients; batching per client per drain is the throughput upgrade (§12).
- **A dropped client's last line may be cut short** (a partial send before the close). It is documented in §5.2 and §12.
- **The rate's stop latency is up to `1 s / rate`**, because the sleep is not interrupted by `request_stop()`. At a demo rate of, say, 100 lines/s, that is 10 ms.
- **No manual `nc` demo yet:** the application is wired in M8, so the publisher has only been exercised through the tests.

## M8: Application wiring and shutdown

**What the AI produced:**
- The design in requirements §6.6 with eight open questions in one batch, each with a recommendation (#82). I approved it with every recommendation (#83, DD-24).
- Code: `AppConfig`, `parse_args`, `usage` (`include/mda/core/cli.hpp`, `src/core/cli.cpp`); `format_stats` (`include/mda/core/stats.hpp`, `src/core/stats.cpp`); `QuoteBook::current()` (`quote_book.hpp/.cpp`, the update construction moved into `make_update()`); `Application` (`include/mda/engine/application.hpp`, `src/engine/application.cpp`); `main` (`apps/mda_aggregator.cpp`), now linked with `mda_engine`.
- Tests: `tests/unit/core/cli_test.cpp` (16 accepting rows, 35 rejecting rows, `--help`, `FormatStats`); a `current()` check on every step of the M3 `QuoteBookScenario` rows; `tests/unit/engine/application_test.cpp` (`EndToEnd/{Default,TinyQueues,Paced}`, `StopBeforeFeedsFinish/{DefaultQueues,TinyQueues}`, lifecycle, busy port, `SPOOF`); a new executable `mda_e2e_tests` (`tests/e2e/process_test.cpp`: `Signals/{Sigint,Sigterm,SigintUnderLoad}`, `SecondSignalDuringShutdownIsIgnored`, `BadCommandLine/*`, help, busy port, `SPOOF`); `TestClient::eof()`. 380 tests in total.
- README: the run section with the `nc` demo, the exit codes and the two test executables.

**How it was checked:**
- **Design first, one batch of questions** (#82–#83).
- **Builds and tests.** debug, asan, tsan and a Clang build pass with no warnings (380 tests). On the final code, the 19 M8 application and process tests passed 30 repeats under debug, and the full suite passed 10 rounds under tsan. Before the last three tests were added, both full test executables had passed 20 rounds under debug.
- **Mutation check.** 18 mutations (table in requirements §6.6.5). The first run had five survivors. Three of them showed real gaps, and the AI added a test for each: `SecondSignalDuringShutdownIsIgnored` (signals blocked after `start()`), `Signals/SigintUnderLoad` (stats printed before `stop()`) and `StopBeforeFeedsFinish/TinyQueues` (publisher stopped before the aggregator). Each is now caught 5 of 5 times. Three ordering mutations are equivalent: with the M4/M6 contracts no accepted quote can be lost in any order, so the §7 order is defence in depth. One (every source on the same seed) is an accepted gap.
- **Static checks.** clang-format and clang-tidy are clean.
- **Manual demo** (release build, `--rate 2`): one `nc` client sent `SNAPSHOT EURUSD`, `SNAPSHOT USDJPY` and `HELLO` (got a `BBO`, `ERR unknown USDJPY`, `ERR bad command`). A second sent `SUBSCRIBE GBPUSD` and got `OK`, the image and seven updates with `seq` 4 to 10. SIGINT gave exit code 0, `stopping on SIGINT` on stderr, and stats with `processed == accepted` and `received == published`.

**Changes during the milestone (made by the AI itself):**
- **A broken mutation harness, found and fixed.** The first mutation run restored each file with its old timestamp, so ninja did not rebuild it, and every mutant stayed in the binaries during the mutations after it. Unrelated tests failed and looked like catches. The AI noticed this (the capacity mutation "failed" an `Application` test), confirmed that the sources were intact, touched the restored files, and re-ran everything.
- **One test bug:** the end-to-end comparison included `format_bbo`'s trailing `\n`, which the reader strips.
- **clang-tidy's De Morgan suggestion was rejected:** `!(r >= 0 && r <= 1)` became an explicit `std::isnan(r) || r < 0 || r > 1`, not `r < 0 || r > 1`, which would accept NaN.
- **A check that the printed counters balance** was added to the process test before the mutation run, because checking only the names could not catch stats printed too early.
- The process test spawns the binary with an empty signal mask and default actions for SIGINT and SIGTERM, because a background job of a non-interactive shell starts with SIGINT ignored.
- Test bodies moved into helpers that return `AssertionResult` (clang-tidy's complexity limit).

**Changes I required:** none yet.

**Open concerns:**
- **Two unexplained intermittent failures in the mutation runs.** `aggregator-before-feeds` was "caught" in 2 of 10 runs and `seed-not-per-source` in 1 of 9. The script recorded only "caught", not which test failed, and it has not been reproduced since: 0 in 8 targeted reruns, 0 in 20 rounds of both full suites and 15 rounds of the M8 suites on unchanged code, 0 in 10 tsan rounds. Some test may fail intermittently under load.
- **The §7 order is not enforced by any test,** because it is not needed for correctness with the current contracts (§6.6.5). Only publisher-before-aggregator is observable.
- **Most published books are crossed across sources** (`crossed=1` on most demo lines). ~~The generator draws each source's bid and offer independently within ±0.1% of the base price (DD-22)~~ **Corrected in M9:** the generator draws each source's bid within ±0.1% of the base price and sets the offer 0.01% above it (`src/sim/quote_generator.cpp`), so the offset between sources is ten times the spread, and one source's bid is often above another's offer. That is valid under V-5 and the crossed-book rule, but it does not look like a real market. ~~A narrower spread per source would fix it.~~ A narrower offset between sources (or a wider spread) would fix it.
- **Shutdown takes up to `1 s / rate`** with a rate (M7 concern): at `--rate 1` about 1 s.
- **`--listen` binds 127.0.0.1 only** (FR-9, DD-23).

### M8 follow-up: book log (#91–#92, DD-25)

**What the AI produced:** after the demo I asked how to see that the BBO is computed correctly (#91). The AI offered three options, recommended an optional book log written by the aggregator thread, and asked four questions with defaults, which I accepted (#92). Code: `QuoteBook::quotes()`, `format_book` (`include/mda/core/book_log.hpp`, `src/core/book_log.cpp`), `AggregatorCore::set_book_observer`, `Aggregator::set_book_log`, `--book-log` in the CLI and `Application`. Tests: a `FormatBook` table, an observer test, two CLI rows, `BookLog.EveryLineHasTheCorrectBest` (recomputes the best on every line of a real run), an unwritable-path test in the test process and in the process tests. 392 tests in total.

**How it was checked:** a manual run with `--rate 5` (30 lines = `processed`, 26 `changed` = `emitted`); 7 mutations, all caught; debug, asan, tsan and Clang pass; the book-log tests passed 20 repeats; clang-format and clang-tidy clean.

**Changes during the work (made by the AI itself):** one test bug (the parser read `SRC_B,` as a source on crossed lines); `apply_option` split into small setters because the new option pushed it over clang-tidy's complexity limit; `set_book_log` is a method rather than a constructor parameter, so the aggregator's constructor stays `noexcept`.

**Open concerns:** the log is I/O on the aggregator thread (NFR-4). It is off by default and documented for use with `--rate`; unpaced, it slows the whole pipeline down. The checker verifies prices only; the tie rule (which source holds an equal best) is covered by the M3 scenario tables.

## M9: Design documentation and README

**What the AI produced:**
- An outline first (#98): the sections of `docs/design.md`, the README changes and nine open questions with defaults. I approved it and added two sections: the cost of one tick in big-O, with and without pending updates, and the latency the timed waits add (#99, DD-26).
- `docs/design.md`: architecture and components (the §1 diagram copied), data flow and ownership, the concurrency model (one row per shared object with the test that backs it), the cost of one tick, the latency of the timed waits, eight decisions with the alternatives rejected, assumptions, error handling, the testing strategy with a mutation summary per milestone, the status of the brief's optional extensions, limitations, and production evolution.
- `README.md`: status line, `from_chars` and `nc` prerequisites, a release build before Run, real captured `nc`, stats and book-log output, an exit-code table, and "where to read next".
- Stale text fixed: the requirements header ("design.md (M6) will cover…", "draft for review"), §13's time estimate (struck through, changed in review), a wrong test-helper path in §6.5.6 (`tests/unit/engine/test_client.hpp`, wrong since M7), the roadmap's test layout (no `net`), the README's Clang command (it reconfigured `build/debug`), and the M8 concern above about the generator.

**How it was checked:**
- **Claims against the code.** Every row of the concurrency, cost and latency tables was checked against the source it names (`bounded_mpsc_queue.hpp`, `spsc_ring.hpp`, `quote_book.cpp`, `pending_publish_queue.hpp`, `aggregator.cpp`, `publisher.cpp`, `feed_handler.cpp`, `application.hpp`), and every test it names exists.
- **Real output.** The README samples come from one run of the release binary (`--rate 2`, three sources, two instruments, `--book-log`): exit code 0, `processed == accepted`, `received == published`.
- **Links.** A script resolved every relative link, every `#anchor` (GitHub's heading slugs) and every code path in the README, design.md, requirements.md and the roadmap. The only misses are a glob and the deleted `mda_feed_sim.cpp`, which is mentioned as history.
- **Clean clone.** The README's commands, run in a fresh clone with the new documents: debug, release, asan and tsan configure, build and pass; the Clang build passes.
- **Mermaid.** No `;` in the copied diagram.

**Things the AI was not sure of, flagged for review:**
- **NFR-5's latency target is probably not met.** This comes from reading the code, not from a measurement: the publisher learns of a new update only when its 1 ms `poll` returns, because the ring has no file descriptor. design.md §5 says so and proposes an `eventfd` (DD-26). Nothing has been measured.
- **"A lock-free MPSC is a drop-in later"** (requirements §6, DD-7) overstates it: `push_for` and `pop_batch` block, so a lock-free queue would still need a wait mechanism. design.md says "not a drop-in"; requirements §6 is left as written.
- **The async-handler alternative for signals** comes from requirements §4 ("No async signal handlers are needed"). It was not one of DD-24's options.
- **Stale-quote expiry:** requirements §11 says the aggregator "wakes on a timer"; today it waits with a timeout only while updates are pending. design.md §10 says expiry needs that change.

**Open concerns:** the cost and latency sections are analysis, not measurements. M11's benchmark target would measure them.

**My review:** I approved the outline with all nine defaults and asked for two more sections, the cost of one tick and the latency of the timed waits (#99). I approved the commit, tag and push (#100).

## M10: Self-review

**What the AI produced:**
- A review plan with eleven open questions, each with a default (#108). I approved every default, cut the tsan repeats from 20 to 3 and asked for medium effort, about 15 minutes (#109).
- The gates: debug, release, asan and tsan (×3) presets, the Clang build, clang-format, and clang-tidy on every `.cpp`. All clean except one test failure under `release -j12`.
- `/code-review medium` over the whole tree (9 findings) and a fresh read of the seven concurrency files (no defect found).
- A findings report, written up at my request as [docs/review-summary.md](../docs/review-summary.md) (#111): 15 findings, none blocking, verdict "approve with changes", and 12 latency points.

**How it was checked:**
- **Every tool finding against the code.** Six of the nine `/code-review` findings were already documented limitations or deliberate choices (design.md §8, §11, DD-26), and one cited a line that does not exist (428 in a 74-line file).
- **The one gate failure was reproduced, not dismissed.** `Signals.ExitsZeroAndPrintsStats/SigintUnderLoad` failed once under `release -j12`. 30 repeats on an idle machine passed; with 12 busy loops saturating the CPUs, the `Sigint` and `Sigterm` rows failed with every counter at 0. The binary was correct; the test signals before any quote is accepted and then requires `accepted != 0` (A1).

**Findings and decisions** (details and failure scenarios in [docs/review-summary.md](../docs/review-summary.md)):

| # | Finding | Severity | AI recommendation | Decision |
|---|---|---|---|---|
| A1 | `Signals.*` flaky under CPU load (test bug); probable cause of the M8 intermittent failures, not proven | non-blocking | Fix the test | **Deferred** (#113): no code changes in M10 |
| A2 | requirements §6 calls a lock-free MPSC a "drop-in" | non-blocking | Fix the wording | **Deferred** (#113) |
| A3 | requirements §11 says the aggregator "wakes on a timer" | non-blocking | Fix the wording | **Deferred** (#113) |
| A4 | `closed()`-after-drain mutation not caught | non-blocking | Helper plus scripted-ring test | **Deferred** (#113) |
| D1 | Half-closed client dropped | non-blocking | Defer, document | Deferred |
| D2 | `EMFILE` on accept spins the publisher | non-blocking | Defer, document | Deferred |
| D3 | Subscriptions per client unlimited | non-blocking | Defer, document | Deferred |
| R1 | 1 ms poll breaks NFR-5 (tool rated it "important") | — | Reject: known (DD-26); a latency point, not a defect | Rejected |
| R2 | `slow_clients` counts clients that left | — | Reject: documented (design §11) | Rejected |
| R3 | `Aggregator::stop` spins without a publisher | — | Reject: documented; §7 order prevents it; wrong line number | Rejected |
| R4 | `--help` matched as an option value | — | Reject: contrived; usage text is safe | Rejected |
| R5 | `--sources SPOOF` exits 1, not 2 | — | Reject: deliberate (design §8) | Rejected |
| R6 | Timeout overflow in `push_for`/`pop_batch_for` | — | Reject: documented precondition | Rejected |
| R7 | `join()` throwing in `stop()` | — | Reject: unreachable | Rejected |
| R8 | Thread-body exception terminates | — | Reject: deliberate (DD-21 Q8) | Rejected |

The latency points (L1–L12) are recorded in DD-27. The AI's top two: an `eventfd` wake-up for the ring (L1) and `TCP_NODELAY` on accepted sockets (L2, found in this review). None implemented.

**Things the AI was not sure of, flagged for review:** A1 as the cause of the M8 intermittent failures (the M8 script never recorded which test failed); L2's ~40 ms figure (the usual Linux delayed-ACK interaction, not measured here).

**Open concerns:** the flaky `Signals` rows (A1) remain in the suite: they can fail on a loaded machine. Requirements §6 and §11 keep the two inaccurate sentences; design.md and the review summary state the correct position.

**My review:** I approved the plan with all defaults, 3 tsan repeats and medium effort (#109), asked whether anything was blocking (#110), had the analysis written into `docs/review-summary.md` (#111) and committed (#112), and decided that M10 ends with the review summary: no code changes (#113).

## Post-submission: crossed demo books (DD-29)

**What the AI produced:** two constants in `QuoteGenerator` (offset ±0.01%, spread 0.03%), a tightened price test, a new `SourcesNeverCrossEachOther` test, a relaxed `DifferentSeedsDifferentStreams`, and updated docs with re-captured README output.

**How it was checked:** the argument first: valid bids lie in base × (1 ± 0.0001), so every offer is at least base × (1 + 0.0002), above every bid. `SourcesNeverCrossEachOther` checks it over three sources × 100 000 lines. All presets (debug, release, asan, tsan) 393/393, Clang build, clang-format, clang-tidy on the changed files. A real `--rate 2` run: 42 quotes, no `crossed` in the book log, `crossed=0` on every `BBO` line.

**Changes and rejections:** one existing test failed and was relaxed, not the code: equal lines between seeds are now expected occasionally on the coarser price grid (DD-29). No mutation run: the new test fails for the old constants by construction (the old book was crossed almost always).

**Open concerns:** the `crossed=1` path is no longer seen in the demo; it is covered by `QuoteBook`, `FormatBbo/Crossed` and `FormatBook` unit tests and by `BookLog.EveryLineHasTheCorrectBest`'s check that `crossed` appears exactly when bid > ask.

**My review:** I asked for the simplest fix (#117) and approved the recommended option and the new tag (#118).

## Post-submission: `--crossed-pct` (DD-30)

**What the AI produced:** the `--crossed-pct` option (CLI, `AppConfig`, `FeedConfig`, `QuoteGenerator`), alternating crossing directions per source, nine CLI rows, four generator tests plus a five-row table, one end-to-end book-log test, and docs.

**How it was checked:** the price bounds argued first (DD-30) and checked by `CrossingQuotesCrossEveryOtherKind` over 100 000 lines. Mutation check, 5 mutations, all caught: one direction for every source (`BookLog` at 100), half the chance (`CrossedPctTest`), shift 0.0004 (`CrossingQuotesCrossEveryOtherKind`), 100 rejected (`CliAccepts/CrossedPctHundred`), option not passed to the feeds (`BookLog`). All presets 410/410, Clang, clang-format, clang-tidy (a cognitive-complexity warning fixed by moving one run into an `AssertionResult` helper). Real runs at 0, 1, 10, 50 and 100 measured the share of crossed books.

**Changes and rejections:** the AI changed its own approved proposal (one direction) to alternating directions after finding it could not cross at 100%; told the user in the reply and in DD-30.

**Open concerns:** N is a per-line chance, not the share of crossed books (accepted in #120). With one source, nothing can cross.

**My review:** I asked for a suggestion first (#119), chose the whole-number percentage and accepted the per-line meaning (#120).
