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
- [M0] **Keep the core free of I/O and threads.** `core` and `queue` do no I/O and start no threads, so the hard logic can be unit-tested without sockets or timing (NFR-6, roadmap §2).

## Domain (market data aggregation)
- [M0] **A crossed book across sources is valid information.** Best bid from A above best offer from B is published and flagged (`crossed=1`), not suppressed. A crossed quote *from a single source* (bid > offer) is invalid and rejected (V-5).
- [M0] **A locked quote (bid == offer) is valid** (V-5).
- [M0] **For equal timestamps from the same source, the last value wins.** Older timestamps are dropped as out-of-order (V-7).
- [M0] **Feed handlers check that a source is who it claims to be (V-3).** The source id in each message must match the connection's configured source, so one feed cannot overwrite another's quotes.
- [M0] **Real client protocols are per instrument.** "Snapshot everything" and file dumps are not realistic, so clients get only `SNAPSHOT <instr>` and `SUBSCRIBE <instr>` (DD-9).

## C++ and code
- [M1] **Parsing doubles with `std::from_chars` depends on the standard library version** (libstdc++ ≥ 11, libc++ ≥ 20). `cmake/ToolchainChecks.cmake` checks for it. Since M2 the parser uses only `from_chars`, and configuration fails with a clear message if it is missing (DD-14).
- [M2] **`from_chars` alone gives the strict number grammar the feed needs, so there is no `strtod` fallback** (DD-14).
  - It rejects leading whitespace, a `+` sign and hex floats.
  - It reports overflow and underflow to zero as `result_out_of_range`, but accepts subnormal values.
  - It is locale-independent.
  - `strtod` differs on every one of these points, and a fallback would have needed extra code and a second test path to match.
  - `nan`, `inf` and `infinity` still parse, so V-4 counts them, not V-1.
- [M1] **Apply `-Werror` through the `mda_warnings` interface target, never globally.** A global flag would break third-party code such as GoogleTest.

## Unit tests
- [M0] **Test blocking behaviour explicitly.** The MPSC queue needs tests that it blocks when empty (woken by a push or `close()`) and when full (woken by a pop or `close()`), not only push/pop tests (requirements §9).
- [M0] **Force conflation with a tiny ring.** Give the aggregator core a ring of capacity 1–2 to drive conflation and check publish order deterministically, with no threads (requirements §9).
- [M2] **Use named table rows.** Give each `TEST_P` case a `name` field and pass a name generator to `INSTANTIATE_TEST_SUITE_P`. Then ctest shows `Table/ValidateTest.ReportsFirstBrokenRule/NanBidWithHigherOffer` instead of `/37`, and a failing rule is obvious (`tests/unit/core/`).
- [M2] **Test the order rules are checked in, not just each rule.** Rows that break two rules at once check which one is reported. NaN bid with a lower offer must report V-4, not pass V-5, because NaN comparisons are always false (`src/core/validation.cpp`).
- [M1] **Concurrency tests must also pass under the `tsan` preset.** Passing under debug alone says little about races.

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
- [M1] **Pin FetchContent dependencies by URL and SHA-256**, so every build gets exactly the same dependency.
