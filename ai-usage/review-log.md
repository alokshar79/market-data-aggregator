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
