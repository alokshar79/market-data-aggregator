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
