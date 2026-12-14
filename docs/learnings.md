# Learnings

What we have learned while building this project, collected over the milestones so it is not lost between AI sessions. `CLAUDE.md` imports this file, so every session starts with it.

**How to maintain it**
- Add entries **when something is learned**: a bug's cause, a surprising tool behaviour, a domain rule, a test technique, a rejected approach. At the latest, add them before the milestone's AI-usage commit.
- One bullet per learning: **what** we learned, **why it matters**, and a pointer to where it shows up (`file`, FR/DD id, or commit). Tag it with the milestone, e.g. `[M3]`.
- Keep it short. If a learning turns out to be wrong, correct it or remove it; don't let two contradicting bullets stand.
- Decisions with alternatives belong in `ai-usage/design-decisions.md`. This file holds the *lessons* that should shape future work.

---

## Architecture
- [M0] **The shape is feed handlers → MPSC → one aggregator thread → SPSC → publisher.** The aggregator is the only owner of quote state, so it needs no locks. Each thread owns its own resources, and shutdown runs from upstream to downstream (requirements §4, §7; DD-5).
- [M0] **The two queues are full in different ways.** When the ingest queue is full the producer blocks, so backpressure travels back to the source through TCP and no update is lost. The publish side must never block the aggregator, so it conflates instead (requirements §6; DD-7).
- [M0] **Conflation has to preserve order.** An unordered "dirty set" loses publish order. The pending-publish queue is a FIFO in which new updates never overtake older ones, and a conflated update replaces the old value **in its existing slot**. Moving it to the back could keep a busy instrument from ever being published (requirements §6.1; DD-10).
- [M0] **Sequence numbers must match what a subscriber sees.** Clients subscribe per instrument, so `seq` is per instrument. A global `seq` would show gaps from other instruments' updates and hide real conflation gaps (DD-10).
- [M3] **Decouple the pending-publish queue from the ring with a `bool try_push(T&)` callable.** The callee may move from the update only when it returns true. The queue needs no ring type, so M3 tests it with a fake ring and M4 can plug in the SPSC ring unchanged (`include/mda/core/pending_publish_queue.hpp`).
- [M0] **Keep the core free of I/O and threads.** `core` and `queue` do no I/O and start no threads, so the hard logic can be unit-tested without sockets or timing (NFR-6, roadmap §2).
- [M4] **A lock-free consumer must read `closed` before its last emptiness check.** Read `closed()` (acquire), then drain. Stop only if it was closed *and* nothing was drained. Checking `closed()` after an empty `try_pop` races: the producer can push and close in between, and the last item is lost (requirements §6.2.2, `SpscRing::closed`).
- [M4] **Close wakes blocked producers with failure, not success** (DD-20, Q3). Otherwise a producer blocked on a full queue whose consumer has stopped never returns. No accepted update is lost because the shutdown order joins the producers before `close()` (§7).
- [M5] **Split a threaded component into a core step and a thin thread.** `AggregatorCore` (core) holds all the decisions and takes the `try_push` callable, so it is tested with no threads and without depending on `queue`. `Aggregator` (engine) has only the loop and shutdown, so its threaded tests cover just those (DD-21, Q1).
- [M5] **Group shared counters by the thread that writes them, each group on its own cache line.** Relaxed `fetch_add` is enough for counters, and the groups keep one writer's updates from invalidating another's line (`include/mda/core/stats.hpp`, DD-21 Q2).
- [M6] **A generator that writes wire-format text keeps the whole decode path live.** The simulated sources write §5.1 lines and the feed handler parses them, so the parser and V-1 run in the real pipeline, not only in unit tests. A real feed replaces only the generator (DD-22).
- [M6] **A timed push lets a producer blocked on a full queue see its stop flag.** Under the §7 order the aggregator is still popping, so the push completes anyway. `push_for` matters when nothing drains (tests, unwinding after an error), where a blocking push would hang `stop()` and the destructor (DD-22 Q1).

## Domain (market data aggregation)
- [M0] **A crossed book across sources is valid information.** Best bid from A above best offer from B is published and flagged (`crossed=1`), not suppressed. A crossed quote *from a single source* (bid > offer) is invalid and rejected (V-5).
- [M0] **A locked quote (bid == offer) is valid** (V-5).
- [M0] **For equal timestamps from the same source, the last value wins.** Older timestamps are dropped as out-of-order (V-7).
- [M0] **Feed handlers check that a source is who it claims to be (V-3).** The source id in each message must match the connection's configured source, so one feed cannot overwrite another's quotes.
- [M3] **On a price tie, the holder keeps the best.** Only a strictly better price takes it. When the holder moves away and several sources tie, the first source seen for the instrument wins. Only the best price matters, so no timestamp priority. The named source can differ between runs (it depends on arrival order across threads), so end-to-end tests must check prices, not sources (FR-6, DD-16).
- [M3] **If a field is published, a change to it must trigger an update.** `bid_src`/`offer_src` are part of the image, so FR-7 checks source as well as price. With the DD-16 tie rule the source can change at an unchanged price (DD-18).
- [M3] **An aggregated update takes its timestamps from the quote that triggered it.** Taking the later timestamp of the two best quotes goes backwards when the trigger leaves the best and the best falls back to older quotes (DD-15).
- [M0] **Real client protocols are per instrument.** "Snapshot everything" and file dumps are not realistic, so clients get only `SNAPSHOT <instr>` and `SUBSCRIBE <instr>` (DD-9).
- [M6] **For an aggregator, synthetic prices only need to stay near each other across sources.** A base price ± a random offset does that with no state. The first version used a random walk per source; independent walks drift apart (about 0.6% over a million lines), which needed mean reversion to fix, and the extra machinery was removed in review (DD-22, `src/sim/quote_generator.cpp`).

## C++ and code
- [M1] **Parsing doubles with `std::from_chars` depends on the standard library version** (libstdc++ ≥ 11, libc++ ≥ 20). `cmake/ToolchainChecks.cmake` checks for it. Since M2 the parser uses only `from_chars`, and configuration fails with a clear message if it is missing (DD-14).
- [M2] **`from_chars` alone gives the strict number grammar the feed needs, so there is no `strtod` fallback** (DD-14).
  - It rejects leading whitespace, a `+` sign and hex floats.
  - It reports overflow and underflow to zero as `result_out_of_range`, but accepts subnormal values.
  - It is locale-independent.
  - `strtod` differs on every one of these points, and a fallback would have needed extra code and a second test path to match.
  - `nan`, `inf` and `infinity` still parse, so V-4 counts them, not V-1.
- [M3] **Capture the "before" state before you mutate.** `QuoteBook::apply` first read the old best prices after storing the new quote. When the stored quote belongs to the current holder, the "old" price is already the new one and a change is missed. The AI found this while writing the code. A mutation run showed which test rows catch it (`src/core/quote_book.cpp`).
- [M3] **GCC's `-Wextra` warns on partial aggregate initialisation** (`T{x}` with members left out, `-Wmissing-field-initializers`), even when they have default initialisers. In tests, use a small helper or constructor instead.
- [M1] **Apply `-Werror` through the `mda_warnings` interface target, never globally.** A global flag would break third-party code such as GoogleTest.
- [M4] **GoogleTest finds `PrintTo` / `operator<<` by ADL, which ignores anonymous namespaces.** A printer for `mda::PopStatus` defined in the test's anonymous namespace is never used, and GCC fails on `-Wunused-function`. Print through a wrapper type that lives in the anonymous namespace (`Batch` in `tests/unit/queue/bounded_mpsc_queue_test.cpp`).
- [M4] **clang-tidy flags `std::unique_ptr<T[]>` as a C-style array.** A `std::vector<T>` built once and never resized does the same job, but `std::vector<bool>` packs elements into shared bytes, so two threads writing neighbouring slots would race. `SpscRing` rejects `bool` with a `static_assert` (DD-20, Q5).
- [M5] **A relaxed counter is not a synchronisation channel.** The aggregator adds to `published` after its `try_push`, so a consumer can pop an update before it is counted, and a test that checked the count straight after the pop failed. Read counters after `join()`, or after a mutex hand-over that happens after the add (`tests/unit/engine/aggregator_test.cpp`).
- [M5] **clang-tidy flags reference data members** (`cppcoreguidelines-avoid-const-or-ref-data-members`) unless the class explicitly deletes copy and move. That is right for objects that hold references to shared state (`AggregatorCore`, `Aggregator`).
- [M6] **The standard random distributions are not specified exactly.** The same seed gives different numbers under libstdc++ and libc++. `std::mt19937_64` is specified, so build doubles from its top 53 bits by hand for streams that repeat everywhere (DD-22 Q5).
- [M6] **clang-tidy's `bugprone-use-after-move` flags a retry with an item that a "moves only on success" call refused** (`push_for` in a loop). The code is correct by contract, so a `NOLINTNEXTLINE` with the reason is right there, as in the M4 tests.

## Unit tests
- [M0] **Test blocking behaviour explicitly.** The MPSC queue needs tests that it blocks when empty (woken by a push or `close()`) and when full (woken by a pop or `close()`), not only push/pop tests (requirements §9).
- [M0] **Force conflation with a tiny ring.** Give the aggregator core a ring of capacity 1–2 to drive conflation and check publish order deterministically, with no threads (requirements §9).
- [M2] **Use named table rows.** Give each `TEST_P` case a `name` field and pass a name generator to `INSTANTIATE_TEST_SUITE_P`. Then ctest shows `Table/ValidateTest.ReportsFirstBrokenRule/NanBidWithHigherOffer` instead of `/37`, and a failing rule is obvious (`tests/unit/core/`).
- [M2] **Test the order rules are checked in, not just each rule.** Rows that break two rules at once check which one is reported. NaN bid with a lower offer must report V-4, not pass V-5, because NaN comparisons are always false (`src/core/validation.cpp`).
- [M3] **Scenario tables for stateful classes.** Each row is a named sequence of steps with the expected result per step. The step checker also asserts invariants on every step, for example that `seq` does not move without an update and that timestamps come from the trigger. Every row then tests more than its headline rule (`tests/unit/core/quote_book_test.cpp`).
- [M3] **Check that the tests catch the rule, not just that they pass.** Temporarily break the rule (for example `>=` instead of `>` for ties) and see which rows fail. It is cheap for core logic, and it found that the tie rows really test stickiness.
- [M1] **Concurrency tests must also pass under the `tsan` preset.** Passing under debug alone says little about races.
- [M4] **Show that a thread is blocked with a wait counter, not a sleep.** The queue sets `waiting_producers()` / `consumer_waiting()` under its mutex just before `wait`, which releases the mutex atomically. A test that sees the counter knows the thread is inside the wait with a false predicate, so "it has not returned" is a fact, not a timing guess. A missed wake-up shows up as a hang that ctest's timeout catches (`tests/unit/thread_helpers.hpp`).
- [M4] **Memory-ordering bugs can pass every value check on x86; only TSAN catches them.** Changing the ring's `tail_` store from release to relaxed still delivered every value in order (x86 is strongly ordered), but TSAN reported a data race on the slot. A missing `notify_all` (`notify_one` instead) showed up as a hang. For mutation runs, pass a short `ctest --timeout`.
- [M4] **Helpers that return `AssertionResult` also keep thread tests under the complexity limit.** Put the threads, loops and checks in a helper (`run_laps`, `run_mpsc_stress`, `all_block_until_woken`) and leave a few `EXPECT`s in the `TEST` body.
- [M5] **A real single-threaded ring cannot model space that appears mid-batch.** After the before-batch flush, anything still pending means the ring is full, so an update that skips the pending queue is refused anyway. The mutation check showed that the scenario table missed both an overtaking bug and a missing after-batch flush. A scripted fake whose `try_push` answers come from a list catches both deterministically (`AggregatorCoreScriptedRing`).
- [M5] **Set up the input before starting the thread to make a wait counter meaningful.** With both quotes pushed before `start()`, the first `pop_batch` takes them together and the queue is never empty before that batch, so `consumer_waiting()` can only become true once the batch has been processed. The test then knows exactly where the thread is (`TimeoutFlushesPendingWithoutNewQuotes`).
- [M5] **Give spins a deadline that fails rather than hangs.** `spin_until_for` (10 s) reports which condition never came. The deadline does not decide correctness: the test passes as soon as the condition arrives, so a slow machine cannot make it fail (`tests/unit/thread_helpers.hpp`).
- [M6] **Tag generated data with the outcome it should have.** Each generated line carries the rule it breaks, so a threaded test compares `Stats` with the tags of a second generator with the same seed exactly, and a unit test checks every tag against the real parser and validator (`tests/unit/engine/feed_handler_test.cpp`).
- [M6] **Table rows need an `operator<<` that prints their name.** Without one, ctest names value-parameterised tests after the raw bytes of the row ("16-byte object <8E-09 …>") even when the suite has a name generator.
- [M6] **Avoid exact boundaries when a test floors a double product.** `floor(rate × t)` at t = 1 ms and rate 1000 depends on how 0.001 rounds, so the first M6 `Pacer` table used times like 1001 µs. The `Pacer` was later removed (DD-22), but the lesson holds for any test of time arithmetic.
- [M6] **A test that always drains faster than a timeout cannot catch "drop on timeout".** The mutation run showed it. `BlockedQuoteSurvivesPushTimeouts` sets a 1 ms timeout and waits 50 ms. That is the suite's one sleep: a correct handler passes whatever its length, so it is not a sleep for correctness.

## Tooling and process
- [M0] **Mermaid treats `;` as a statement separator**, even inside message text. It broke a sequence diagram.
- [M0] **How `/export` behaves:**
  - It writes the **whole session** from the start, not just what is new.
  - It **collapses tool calls** into one-line summaries.
  - It saves to the repo root under a default name unless you type a path, e.g. `ai-usage/transcripts/session-NN.txt`.
  - The export can contain local paths from IDE notices. Check it before committing.
- [M0] **Comments the user gives when rejecting an edit are prompts too.** Log them word for word. One-line summaries of AI suggestions were not enough; the options and reasoning go in `design-decisions.md` (DD-8, prompt #8).
- [M0] **Commit the original design before changing it**, so the history shows what the AI proposed and what the user changed (DD-4 → DD-5).
- [M2] **clang-tidy and GoogleTest assertions.**
  - `bugprone-unchecked-optional-access` does not treat `ASSERT_TRUE(opt.has_value())` as a check, and it flags `.value()` too. In tests, copy the value out once with `value_or(...)` after the assert.
  - Complex `TEST_P` bodies hit the cognitive-complexity limit because the macros expand. Move the comparison into a helper that returns `::testing::AssertionResult` (`tests/unit/core/parser_test.cpp`).
- [M3] **Take open questions one at a time, and ask for the reasoning.** Asking the AI to explain a recommendation more (#29, #32) exposed a wrong analogy behind it ("an amend loses queue priority") and led to a better option, then to a simpler decision by the user (DD-16).
- [M4] **Review the design as pseudocode before any code.** For the concurrency milestone the user had the AI write interfaces, pseudocode, a correctness argument and the open questions into requirements §6.2 first (#45). The review then happened on about 150 lines of design, and the implementation followed it with one tool-driven change (Q5).
- [M5] **A design review does not show that the tests catch the rules; a mutation run does.** M5's design and test plan were reviewed and approved, yet two of seven mutations passed every planned scenario row. Run the mutation check before declaring a milestone's tests done (DD-21, review log M5).
- [M3] **When a requirement's wording changes, keep the ID, strike through the old text and mark it "changed in review"** (FR-6). The history then shows what changed and why.
- [M3] **Measure time from the session file, not from memory.** The Claude Code session file (`~/.claude/projects/<project>/<session>.jsonl`) timestamps every message. Summing the AI's turns gives the AI time, and the first prompt to the commit approval gives the total. For M3, the user's estimate of about 2 h compared with 3 h 28 min measured, of which the AI time was 12 min (DD-19).
- [M6] **Read the brief's scope boundaries before designing a subsystem.** "Sources may be simulated within the application" made the whole TCP ingest layer (simulator process, sockets, framing, reconnect) unnecessary. The AI designed it anyway, and the user dropped it in review (DD-22). Check what the brief does *not* require before adding infrastructure. The same happened again inside the generator: pacing, a mean-reverting walk and batched counters were each defensible, but together they made the code hard to review, and the user had them replaced by the simplest versions (#64–#65). Offer the simple version first and add machinery only when a requirement needs it.
- [M6] **A mutation must compile to count.** Removing a call under `-Werror` can leave an unused function or parameter, and the build fails before any test runs. Write the mutation so it compiles (`steady_ns() - steady_ns()`, `(void)elapsed`).
- [M1] **Pin FetchContent dependencies by URL and SHA-256**, so every build gets exactly the same dependency.
