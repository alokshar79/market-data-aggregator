# Roadmap: Market Data Aggregation Service (C++ Team Lead take-home)

## Context
The assignment is in `assignment-doc/Home_Assessment.pdf`. It asks for a small C++ app where several simulated sources concurrently push quotes `{source, instrument, bid, offer, timestamp}`. The app keeps the latest valid quote per (source, instrument), works out the best bid (max) and best offer (min) per instrument, and lets consumers read that aggregated view.
- **Must have:** thread safety, RAII, clean shutdown, input validation, automated tests.
- **Budget:** 8–10 hours, within 5 days.
- **The process is graded as heavily as the code:** incremental commits (never squashed), design docs with a diagram, assumptions and trade-offs, a time breakdown, and a **complete chronological AI-usage record** in `ai-usage/`.
- **The interview will cover:** randomly chosen commits, the AI prompts and their outputs, peer review of changes, and adapting the design to a new requirement.

**Decisions made:**
- C++17 + GoogleTest (pulled in with FetchContent).
- We work milestone by milestone: Claude implements a milestone, the user reviews it, then we commit.
- Optional extensions are deferred. The design must leave clean seams so each one can be added cheaply later.

Repo state: an initial commit (README stub), empty `ai-usage/README.md` and `ai-usage/review-log.md`, and the PDF. Remote: `github.com/alokshar79/market-data-aggregator`. Toolchain: GCC 15, Clang 21, CMake 4.2, Ninja, clang-tidy, clang-format. No valgrind, so we use the sanitizers instead.

---

## 1. AI-usage recording protocol (applies to every milestone)

Files in `ai-usage/`:

| File | Content |
|---|---|
| `README.md` | Tools and models used: Claude Code VS Code extension with Claude Opus 5.5 (`claude-opus-5-5`), plus any other tool the user uses (it must be logged manually). How the recording was done. **Recording limitations:** hidden system prompts, subagent internals and tool-harness context are not included. How AI output was reviewed (link to review-log). |
| `prompt-log.md` | **Chronological record of every user prompt, verbatim**: #, date/time, milestone, prompt text, a one-line summary of the AI response, and the outcome (accepted / modified / rejected / abandoned). Includes corrective instructions and dead ends. |
| `review-log.md` | One section per milestone: what the AI produced, what the user checked (diff read, tests, sanitizers), what was changed or rejected, and why. |
| `transcripts/` | Exported Claude Code session transcripts. Exported with Claude Code's `/export` command, then **checked by hand for personal data** (email, local paths, account ids), which is removed before committing. |

**Checkpoint ritual at the end of every milestone:**
1. Build and run all tests (plus the TSAN/ASAN preset from M4 onward). Everything must be green.
2. The user reviews the diff. Any feedback becomes a recorded prompt, and the fixes are applied.
3. Append the milestone's prompts to `prompt-log.md` and a section to `review-log.md`.
4. Export the transcript with `/export`, remove personal data, and save it to `ai-usage/transcripts/`.
5. Update `docs/time-log.md` with the approximate time spent.
6. Commit the code in small logical commits, then make a separate `docs(ai-usage): record milestone N` commit. Tag `mN` so the interviewers can find each stage.

The commit style is Conventional Commits (`feat:`, `test:`, `build:`, `docs:`, `refactor:`, `fix:`). Never squash.

---

## 2. Target architecture (C++17)

```
include/mda/            src/                  apps/main.cpp
  types.hpp   Quote, BestQuote, SourceId, InstrumentId, Timestamp
  validation.hpp/.cpp   validate(const Quote&) -> ValidationResult (enum of reasons)
  clock.hpp             IClock + SystemClock/ManualClock     <- seam: stale expiry, deterministic tests
  update_sink.hpp       IUpdateSink { onUpdate(Quote) }      <- seam: insert a queue / backpressure later
  quote_book.hpp/.cpp   per-instrument: map<source, Quote>, recompute best
  aggregator.hpp/.cpp   implements IUpdateSink; map<instrument, Book>; snapshot API; stats
  listener.hpp          IAggregateListener::onBestChanged    <- seam: async consumers
  stats.hpp             atomic counters accepted/rejected-by-reason <- seam: metrics/logging
  simulated_source.hpp/.cpp  RAII thread, random-walk generator, stop flag, joins in dtor
tests/  (GoogleTest)    docs/ (design.md, diagrams, time-log.md, roadmap.md)
```

**Key design points (each will be documented with the alternatives we considered):**
- **Validation (pure function).** Reject an update if:
  - the source or instrument id is empty;
  - bid or offer is NaN, infinite or ≤ 0;
  - bid > offer (a crossed quote from a single source). bid == offer (locked) is allowed and documented;
  - the timestamp is missing or zero.

  Rejected updates are counted by reason and never touch state.
- **Concurrency.**
  - The aggregator holds `std::shared_mutex` over the instrument map. Lookups take a shared lock; creating a new instrument takes a unique lock.
  - Each `QuoteBook` has its own `std::mutex`, so different instruments update in parallel.
  - Books are held by `std::unique_ptr`, so their addresses stay stable while the map grows.
  - The best bid/offer is recomputed in O(sources) under the book lock. The source count is small, so this is simpler than an ordered structure (trade-off documented).
- **Consumer access.**
  - Pull API: `std::optional<BestQuote> getBest(instrument)` and `std::vector<BestQuote> snapshot()`. Both return copies, so no lock or reference escapes.
  - Push seam: `IAggregateListener`, notified **outside** the book lock. It is synchronous now, and an async queue adapter can be added later.
- **Prices.** Stored as `double`, since we only compare them and do no arithmetic. Fixed-point ticks are documented as the production alternative.
- **Shutdown.** `SimulatedSource` owns its `std::thread` (RAII):
  - `stop()` sets an atomic flag and joins; the destructor calls `stop()`.
  - The app handles SIGINT/SIGTERM through a signal-safe flag.
  - Shutdown order: stop the sources, then the consumer/printer thread, then print the final snapshot.
- **How the optional extensions plug in later:**
  - **Out-of-order updates:** one timestamp comparison in `QuoteBook::apply`.
  - **Stale expiry:** use `IClock` and a TTL while computing the best quote.
  - **Async consumers/backpressure:** a bounded-queue `IUpdateSink` decorator, or a queued listener adapter.
  - **Benchmarking:** a separate `bench/` target.
  - **Logging/metrics:** extend `Stats` and add a logger interface.

---

## 3. Milestones (≈9h total)

| # | Milestone | Main commits | Est. |
|---|---|---|---|
| **M0** | Planning and AI-usage scaffolding: copy this roadmap to `docs/roadmap.md`; fill in the `ai-usage/README.md` skeleton; create `prompt-log.md` (starting with this session's prompts); export the first transcript with `/export`; add `.gitignore` (build dirs). **Recommendation:** do not commit the employer's PDF; add it to `.gitignore`. | `docs: add roadmap`, `docs(ai-usage): recording scaffolding` | 0.5h |
| **M1** | Build skeleton: `CMakeLists.txt` (library `mda_core`, app `mda_app`, `mda_tests`); `CMakePresets.json` (debug, release, asan+ubsan, tsan); warnings `-Wall -Wextra -Wpedantic -Werror`; GoogleTest via FetchContent with `gtest_discover_tests`; `.clang-format`, `.clang-tidy`; one smoke test; README build section. Optional: a GitHub Actions CI job (gcc+clang, tsan). | `build: cmake skeleton…`, `ci: …` | 0.75h |
| **M2** | Domain types and validation, with table-driven tests for every rule and the boundaries (NaN, inf, 0, negative, locked, crossed, empty ids). | `feat: quote types`, `feat: validation`, `test: …` | 1h |
| **M3** | `QuoteBook` + `Aggregator`, single-threaded: latest quote per source replaces the old one; best bid and best offer may come from different sources; one or many sources; unknown instrument → `nullopt`; rejected updates leave state unchanged; `Stats` counters. | `feat: quote book`, `feat: aggregator`, `test: …` | 1.25h |
| **M4** | Concurrency: locking as above, snapshot API, listener seam. Stress tests: N writer threads × M instruments with concurrent readers, checking invariants (best = max/min of the final per-source quotes), run under the **TSAN** preset with no races. | `feat: thread-safe aggregator`, `test: concurrent stress` | 1.25h |
| **M5** | `SimulatedSource` (seeded RNG, configurable rate) + `apps/main.cpp`: CLI args (sources, instruments, duration), a periodic snapshot printer, SIGINT handling and clean shutdown. Tests: start/stop/destructor joins, repeated stop is safe, no leaks under ASAN. | `feat: simulated source`, `feat: app`, `test: lifecycle` | 1.25h |
| **M6** | Documentation: `docs/design.md` (architecture, components, data flow, concurrency model, decisions and alternatives, assumptions/validation rules, limitations, production evolution, how the optional extensions fit); Mermaid component and sequence diagrams; full README (prerequisites, build/run/test, presets). | `docs: design`, `docs: readme` | 1.5h |
| **M7** | Self-review: run `/code-review`, clang-tidy and both sanitizer presets; act on the findings and record which were accepted or rejected in review-log (this is good interview material). | `refactor/fix: …` | 0.75h |
| **M8** | *(Optional, only if within budget)* Extensions in priority order: out-of-order + stale expiry → stats/logging → benchmark → async consumers. Each comes with its own tests and doc update. | per extension | ≤1.5h |
| **M9** | Submission: finish `docs/time-log.md`; list any incomplete items and next steps; do the final AI-usage export; **verify a fresh clone builds and tests pass**; tag `submission-final`; push; send the repo link and final commit hash to the recruiter. | `docs: finalize`, tag | 0.5h |

The user reviews each milestone before we commit, following the checkpoint ritual in §1.

---

## 4. Verification
- `cmake --preset debug && cmake --build --preset debug && ctest --preset debug`: every test passes.
- `tsan` and `asan` presets: build and test with zero sanitizer reports (M4 onward).
- `./build/release/apps/mda_app --sources 4 --instruments 3 --duration 5`: prints changing best bid/offer snapshots; Ctrl-C exits cleanly with exit code 0.
- Final check: fresh `git clone` into a temp directory, then build and test following only the README.
- `ai-usage/prompt-log.md` has an entry for every prompt in every transcript. Spot-check that no email or personal data remains after redaction.

## 5. First actions after approval (M0)
1. Create `docs/roadmap.md` (this plan), `.gitignore`, `ai-usage/README.md`, and `ai-usage/prompt-log.md` (entries #1–#2 from this session), plus the review-log template.
2. Export the current session with `/export` and remove personal data.
3. The user reviews it; then we commit and tag `m0`.
