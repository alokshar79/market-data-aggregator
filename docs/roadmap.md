# Roadmap: Market Data Aggregation Service (C++ Team Lead take-home)

## Context
The assignment asks for a small C++ app that receives simulated quotes `{source, instrument, bid, offer, timestamp}` from several sources at once. It keeps the latest valid quote per (source, instrument), computes the best bid (max) and best offer (min) per instrument, and makes that aggregated view available to consumers.
- **Must have:** thread safety, RAII, clean shutdown, input validation, automated tests.
- **Budget:** 8–10 hours, within 5 days.
- **The process is graded as heavily as the code:** incremental commits (never squashed), design docs with a diagram, assumptions and trade-offs, a time breakdown, and a **complete chronological AI-usage record** in `ai-usage/`.
- **The interview will cover:** randomly chosen commits, the AI prompts and their outputs, peer review of changes, and adapting the design to a new requirement.

**Decisions** (details in [ai-usage/design-decisions.md](../ai-usage/design-decisions.md)):
- C++17 + GoogleTest, pulled in with FetchContent (DD-1).
- Optional extensions are deferred, but the design leaves a clear hook for each (DD-2).
- Work proceeds milestone by milestone: the AI implements a milestone, I review it, then we commit (DD-3).
- **Architecture:** feed handlers → MPSC queue → one aggregator thread → SPSC queue → publisher, over loopback TCP (DD-5 to DD-7, DD-9, DD-10). This replaces the first roadmap's in-process, lock-based design (DD-4). **Changed in review (DD-22):** the sources are simulated inside the application (a seeded generator per feed-handler thread), so the ingest side has no TCP and there is no simulator process. The publisher keeps TCP in its simplest form (DD-23, M7).

**Specification:** [docs/requirements.md](requirements.md) is the single source of truth for behaviour, threads, queues and protocols. This roadmap covers only *how and when* we build it.

Toolchain: GCC 15, Clang 21, CMake 4.2, Ninja, clang-tidy, clang-format. There is no valgrind, so we use the sanitizers instead.

---

## 1. AI-usage recording protocol (applies to every milestone)

| File in `ai-usage/` | Content |
|---|---|
| `README.md` | Tools and models, how the recording is done, recording limitations, how AI output is reviewed. |
| `prompt-log.md` | **Every prompt I give, word for word and in order.** This includes answers to the AI's questions and comments given when rejecting an edit. Each entry has a short response summary and the outcome (accepted / modified / rejected / abandoned / failed). |
| `design-decisions.md` | Every design or process suggestion from the AI: the options it offered (word for word when offered as a choice), its recommendation and reasoning, my decision and why. Suggestions I overrode are recorded too. |
| `review-log.md` | One section per milestone: what the AI produced, how I checked it, and what I changed or rejected, and why. |
| `transcripts/` | Full conversation, exported with Claude Code's `/export`. **I check it by hand for personal data** (email, local paths, account ids) and remove any before committing. |

**Checkpoint ritual at the end of every milestone:**
1. Build. Run all tests and, from M4 onward, the TSAN and ASAN/UBSAN presets. Everything must be green.
2. I review the diff. My comments are logged as prompts, and the fixes are applied.
3. Update the prompt log, the design decisions (for any new suggestion or decision) and the review log. Add any new lessons to `docs/learnings.md` (architecture, code, domain, tests, tooling).
4. Update `docs/time-log.md` with approximate time spent.
5. Commit code in small logical commits, then a separate `docs(ai-usage): …` commit. Tag `mN`.
6. Export the transcript with `/export`, remove personal data, and commit it to `ai-usage/transcripts/`. A transcript covers several milestones, so one export per working session is enough.

Commit style is Conventional Commits (`feat:`, `test:`, `build:`, `docs:`, `refactor:`, `fix:`). Never squash. Push only when I ask.

---

## 2. Code layout

```
include/mda/ + src/
  core/      quote.hpp (Quote, BestQuoteUpdate), parser, validation, quote_book, pending_publish_queue, stats, aggregator_core
  queue/     bounded_mpsc_queue.hpp, spsc_ring.hpp            (header-only templates)
  net/       fd.hpp (RAII Fd), tcp (listen, accept, non-blocking send)   (M7, DD-23)
  engine/    feed_handler, aggregator, publisher, application  (threads live here)
  sim/       quote_generator                                   (synthetic feed lines; no I/O, no threads; DD-22)
apps/        mda_aggregator.cpp                                (mda_feed_sim removed, DD-22)
tests/       unit/ (core, queue, net, engine, sim), e2e/
docs/        requirements.md, design.md, roadmap.md, time-log.md
```
Dependency rule: `core`, `queue` and `sim` have no I/O and no threads (requirements NFR-6). `net` knows nothing about the domain. Only `engine` combines them.

---

## 3. Milestones (≈10 h total)

| # | Milestone | Main deliverables | Requirements | Est. |
|---|---|---|---|---|
| **M0** | Planning, requirements, AI-usage setup | roadmap, requirements, `ai-usage/*`, `.gitignore`, first transcript export | — | 1.0h (spent) |
| **M1** | Build skeleton | `CMakeLists.txt` (`mda_core` lib, two apps, tests); `CMakePresets.json` (debug, release, asan+ubsan, tsan); `-Wall -Wextra -Wpedantic -Werror`; GoogleTest via FetchContent with `gtest_discover_tests`; `.clang-format`, `.clang-tidy`; smoke test; README build section | NFR-1 | 0.5h |
| **M2** | Domain types, line parser, validation | `Quote`, `BestQuoteUpdate`; parser using only `std::from_chars` for integers and doubles (configuration fails if the standard library lacks it for doubles, DD-14); `validate()` for V-1 to V-6; table-driven tests for every rule and boundary | FR-2, FR-4, §2.2 | 1.0h |
| **M3** | QuoteBook and PendingPublishQueue (single-threaded) | latest quote per source; best bid/offer (on a price tie the holder keeps the best, DD-16); `QuoteBooks` creates instruments on first quote (DD-17); update timestamps from the triggering quote (DD-15); crossed flag; V-7 (out-of-order rejected, equal timestamp: last value wins); per-instrument `seq` starting at 1; ordered conflation queue (FIFO, replace in place keeps the slot, flush stops at the first failure) | FR-5 to FR-8, §6.1 | 1.0h |
| **M4** | Queues | `BoundedMpscQueue<T>`: blocking push/pop, `pop_batch`, `close`; tests for **blocking when empty** and when full, waking on close, drain after close, N-producer stress. `SpscRing<T>`: lock-free with acquire/release; tests for wrap-around, full/empty, 1×1 ordering stress. All under **TSAN** | §6 | 1.25h |
| **M5** | Aggregator engine | `Aggregator::process(batch)` core, tested without threads (including a tiny ring that forces conflation and a check of publish order); thread loop with `pop_batch` timeout while items are pending; shutdown drain (flush pending, then close the ring, DD-20 Q4); `Stats` (DD-21) | FR-7, NFR-4, §6.1, §7 | 1.0h |
| **M6** | ~~Network layer, feed handler, simulator~~ Simulated sources and feed handler (changed in review, DD-22) | ~~RAII `Fd`, TCP helpers, `LineFramer`; reconnect with backoff; `FeedSimulator` and the `mda_feed_sim` binary; integration tests over loopback~~ `QuoteGenerator` (seeded; base price ± a random offset; one of eight fixed invalid lines at a configured ratio, each tagged with its rule); `BoundedMpscQueue::push_for`; `FeedHandler` thread (generate, parse, validate incl. V-3, stamp `recv_ns`, push, stop; no pacing); threaded tests | FR-1, FR-2, FR-4, §5.1 | 1.5h |
| **M7** | Publisher (simplest TCP version, DD-23) | `parse_command`/`format_bbo` (core); RAII `Fd` and TCP helpers (`net`); one `poll` loop on 127.0.0.1; per-client input buffer and subscription set; ~~output buffer~~ no output buffer: one non-blocking send per line, a client that cannot take it is disconnected; drains SPSC every 1 ms with the §6.2.2 rule; loopback tests on port 0 (known/unknown instrument, image then stream, only the subscribed instrument, bad command, slow client, shutdown drain) | FR-9, FR-11, FR-16, §5.2 | 1.25h |
| **M8** | Application wiring and shutdown | CLI parsing and validation (FR-15); `Application` owns everything; signals blocked before any thread starts, then `sigwait`; ordered shutdown (§7); final stats printout; **end-to-end test**: app (simulated sources) + subscriber, SIGINT, exit 0, final view correct | FR-13 to FR-15, §7 | 1.0h |
| **M9** | Design documentation and README | `docs/design.md` (architecture, components, concurrency model, decisions and alternatives, limitations, production evolution, extension hooks; reuses the requirements diagrams); README with prerequisites, build/run/test, presets and an `nc` demo | brief §5–6 | 1.0h |
| **M10** | Self-review | `/code-review`, clang-tidy, both sanitizer presets, a fresh pass over the concurrency code; fixes, plus a record of accepted and rejected findings in review-log (interview material). **Changed in review (#113):** no fixes applied; the findings, rejections and latency points are in `docs/review-summary.md`, and the fixes are next steps | — | 0.5h |
| ~~**M11**~~ | ~~*(Optional, only within budget)* Extensions~~ **Skipped in review (DD-28)**; its items are next steps in the README | priority order: stale-quote expiry (`IClock` + TTL) → latency histogram from `recv_ns` → benchmark target | §11 | ≤1.0h |
| **M12** | Submission | complete `docs/time-log.md`; list incomplete items and next steps; final transcript export; **clean clone builds and passes tests**; tag `submission-final`; push; send the repo link and final commit hash | brief §8, §11 | 0.5h |

**Budget:** the core build (M1–M8) was estimated at about 8.5h. ~~Budget guard: if it runs over, cut M11 entirely, then reduce the reconnect backoff (FR-3) to a single retry.~~ **Changed in review (DD-19):** no scope is cut or adjusted to fit the 8–10 h budget. The time actually taken is recorded in `docs/time-log.md`, whatever it is.

---

## 4. Verification
- `cmake --preset debug && cmake --build --preset debug && ctest --preset debug`: all green.
- `tsan` and `asan` presets: zero sanitizer reports.
- Manual demo:
  ```
  ./build/release/apps/mda_aggregator --sources SRC_A,SRC_B --instruments EURUSD,GBPUSD --listen 9000 &
  printf 'SNAPSHOT EURUSD\nSUBSCRIBE GBPUSD\n' | nc localhost 9000   # the TCP publisher (DD-23)
  kill -INT %1   # aggregator exits cleanly with code 0 and prints its stats
  ```
- Clean `git clone` into a temp directory, then build and test following only the README.
- AI records: every prompt in the transcripts appears in `prompt-log.md`. Spot-check that no personal data remains.
