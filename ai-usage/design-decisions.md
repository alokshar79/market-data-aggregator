# Design decisions: AI proposals and my decisions

This file records every design or process suggestion the AI made, what I decided, and why. It complements [prompt-log.md](prompt-log.md), which holds what I asked, and [review-log.md](review-log.md), which records how I checked the output.

Each entry has the same parts:
- **Context**
- **Options as the AI presented them** (word for word where they were offered as a choice)
- **AI recommendation and reasoning**
- **My decision and reasoning**
- **Where it is reflected**

---

## DD-1: C++ standard and test framework (prompt #1 → #2)

**Context:** the brief requires C++17 or later and lets us choose the libraries.

| Option offered by the AI | AI's description |
|---|---|
| C++20 + GoogleTest *(AI recommended)* | "C++20 (std::jthread/stop_token make clean shutdown easy, plus concepts and std::span). GoogleTest is pulled in with CMake FetchContent, so there's nothing to install." |
| C++17 + GoogleTest | "Most conservative choice, exactly the minimum the brief allows. Shutdown has to be written by hand with std::thread and atomics." |
| C++20 + Catch2 | "Same as the first option, but Catch2 v3 instead of GoogleTest." |

**AI recommendation:** C++20, mainly for `std::jthread` and `std::stop_token`, which make cooperative shutdown easier.
**My decision:** **C++17 + GoogleTest.** It is the baseline the brief names and the most widely deployed standard in production trading codebases. Writing thread lifetime and shutdown by hand (`std::thread`, atomics, condition variables) also shows the underlying technique directly.
**Reflected in:** roadmap, and requirements NFR-1.

---

## DD-2: Optional extensions (prompt #1 → #2)

**Options offered (several could be chosen):**
- Out-of-order + stale expiry: "Reject updates older than the stored quote's timestamp, and exclude quotes older than a configurable TTL. Cheap, and it fits naturally into the core."
- Async consumers/backpressure: "Subscriber callbacks fed through bounded queues with a drop/coalesce policy. Medium effort."
- Benchmark: "A small throughput/latency benchmark executable (plain chrono, or Google Benchmark)."
- Logging/metrics: "Minimal counters (accepted/rejected/stale) and a lightweight logger. Low effort."

**My decision:** none chosen yet. *"We will pick optional later if time permits, but our apporach should be like we can accomodate these reqs easily later."*
**Effect:** the design must leave a clear extension point for each one (requirements §11).

---

## DD-3: Way of working (prompt #1 → #2)

| Option offered by the AI | AI's description |
|---|---|
| Milestone-by-milestone *(AI recommended)* | "I implement one milestone at a time. You review it, and we commit only after your approval. That gives real review records for the AI-usage log." |
| You drive, I assist | "You write most of the code. I review, debug and write tests or docs when you ask." |
| I implement all, you review at end | "Fastest, but it gives a weaker review trail and less ownership evidence." |

**My decision:** milestone-by-milestone, as recommended.
**Reflected in:** the roadmap's checkpoint ritual (§1).

---

## DD-4: Initial architecture proposed by the AI (prompt #1) — *later replaced, see DD-5*

The AI's first roadmap (`docs/roadmap.md` §2, as first committed) proposed:
- **Sources:** `SimulatedSource` objects inside the app, each owning a `std::thread` that produces a random walk and calls the aggregator directly through an `IUpdateSink` interface.
- **Aggregator state:** a `std::shared_mutex` over the instrument map (shared lock for lookup, unique lock to add an instrument). Each `QuoteBook` has its own `std::mutex` so different instruments update in parallel. Books are held by `unique_ptr` so their addresses stay stable.
- **Best price:** recomputed in O(sources) under the book lock.
- **Consumer access:** pull API (`getBest(instrument)`, `snapshot()`) returning copies, plus a synchronous `IAggregateListener` hook called outside the lock.
- **Shutdown:** an atomic stop flag and join in each source's destructor. A signal-safe flag in `main`.
- **Queues:** none. An ingest queue was only an extension point (an `IUpdateSink` decorator).

**AI's reasoning:** this is the simplest design that meets the brief. Few moving parts, low latency, and lock scope limited to one instrument.

---

## DD-5: Threading and queue model (prompt #4 → #5) — **overrides DD-4**

**Context:** when asked to write the requirements doc "with details of threads, queues", the AI pointed out that the roadmap had no ingest queue and asked which model the doc should describe.

| Option offered by the AI | AI's description | Sketch offered |
|---|---|---|
| Single aggregator thread *(AI recommended)* | "Each source thread pushes into one bounded MPSC queue. A single aggregator thread owns all state and needs no locks. Consumers read published snapshots, or get updates through per-consumer bounded queues. This makes the queues and backpressure explicit, and it makes the one-tick path easy to draw and reason about." | `Sources → [bounded ingest queue] → Aggregator thread (owns books, no locks) → snapshot (shared_ptr swap) ← pull readers; → [per-consumer queue] → consumer threads` |
| Direct calls + per-instrument locks | "This is the roadmap's current design. Source threads call aggregator.onUpdate() directly under per-instrument mutexes. There is no ingest queue, but one can be added later as a decorator. Lowest latency and least code, but contention is spread across locks and there is no backpressure." | `Sources → Aggregator.onUpdate() shared_mutex(map) + mutex(per instrument) → getBest()/snapshot() ← readers (copies)` |
| Sharded aggregator threads | "Each instrument is hashed to one of K worker threads, and each worker has its own queue. It scales better but adds more complexity than the brief calls for." | `Sources → hash(instrument) → [q0..qK] → worker0..workerK → per-shard snapshots` |

**My decision (my own design, building on the AI's recommended option):**
- Model it on a **real aggregator**. Replace the in-app source threads with **feed-handler ("consumer") threads** that read from an external transport, the role RFA over the network plays in production.
- Use the simplest transport, such as shared memory or TCP.
- Feed handlers push into an **MPSC** queue.
- **Only one aggregator thread**, because aggregation is light work.
- The aggregator pushes into an **SPSC** queue that a **publisher thread** reads. The publisher makes the data available outside the application over TCP, a file, or something similarly simple.

**Why I overrode DD-4:** the in-process design satisfied the brief but hid the most interesting engineering questions: queue choice, backpressure, thread ownership and the shutdown order between stages. Making them explicit is closer to production and easier to discuss in review.

---

## DD-6: Transport (follows DD-5)

**Options:** shared memory or TCP, both suggested by me.
**AI recommendation (accepted): TCP on loopback, for both input and output.** The AI's reasoning:
- Shared memory needs a lock-free ring between processes plus cleanup when a process crashes, which is more risk for little gain at this size.
- TCP gives natural backpressure: when the reader stops reading, the kernel buffer fills and the sender slows down.
- TCP matches how real feeds arrive, and it can be checked by hand with `nc`.

**Trade-off recorded:** about 2–2.5 extra hours of effort (requirements §13).
**Reflected in:** requirements §1 and §5.

---

## DD-7: Queue implementations and full-queue policies (follows DD-5)

The AI proposed these; I accepted them, subject to my review comments on requirements.md.

| | Ingest (MPSC) | Publish (SPSC) |
|---|---|---|
| Implementation | mutex + two condition variables, batch pop | lock-free ring, acquire/release atomics |
| When full | **block** the producer, so backpressure reaches the source over TCP | **never block** the aggregator: mark the instrument dirty and later re-send only its latest state (**conflation**) |

**AI's reasoning:**
- A lock-free MPSC queue is hard to get right. A mutex queue with batch pop is easy to review and fast enough.
- SPSC is the one lock-free structure that is small and well understood.
- On input, completeness matters, so the producer blocks. On output, freshness matters more than completeness, so updates are conflated.

**Alternatives listed:** a lock-free MPSC behind the same interface, and per-client queues if every change must be delivered (requirements §14, question 3).

---

## DD-8: Recording AI transcripts (prompt #4)

**AI's first approach:** a Python script (`tools/export_transcript.py`) to convert Claude Code's `.jsonl` session files into Markdown and redact personal data (the user's e-mail appears in context the tool injects automatically).
**What happened:** the AI tool's safety system stopped the file write, so no script was created.
**Replacement (accepted):** export each session with Claude Code's built-in `/export` command at every milestone, then check and redact by hand. This limitation is disclosed in [README.md](README.md).

---

## DD-9: Requirements review: client protocol and scope (prompt #10)

**AI proposal (requirements draft):**
- FR-10: `SNAPSHOT` of all instruments, plus `GET <instrument>`.
- FR-11: `SUBSCRIBE` to everything.
- FR-12: an optional periodic snapshot file.
- FR-13: a `STATS` command.

**My decision:** drop FR-10 (*"Not a real world requirement"*) and FR-12. Clients get only **`SUBSCRIBE <instrument>`** and **`SNAPSHOT <instrument>`**.
**How the AI applied it:**
- Kept the requirement IDs stable: FR-10 and FR-12 are struck through and marked "removed in review", and `SNAPSHOT <instrument>` is the new FR-16. Existing references stay valid and the review trail shows in the doc.
- `STATS` fell outside the two commands, so the counters (FR-13) are now printed at shutdown instead.
- Added: subscribing to an instrument not seen yet is allowed, several subscriptions can share one connection, and unknown or bad commands get `ERR` responses.

**Other review decisions:**
- **Crossed book across sources:** publish it and flag it (`crossed=1`), as the AI proposed.
- **Equal timestamps from the same source:** keep the last value, as the AI proposed.
- **MPSC tests:** I added a requirement for a unit test of **blocking when empty**.

---

## DD-10: Conflation and publish order (prompt #10)

**AI proposal (requirements draft, §6):** if the SPSC ring is full, add the instrument to an unordered **dirty set**, and re-send the latest state of dirty instruments "after the next pop". Sequence numbers were global.
**My review:** *"For assignment purpose, lets conflate it. But question is when conflated data is being published. Conflated data should be pulished in order on publish queue once queue gets space."* The draft did not say when conflated data is published, and an unordered set gives no ordering guarantee.
**AI refinement (accepted, requirements §6.1):**
- **Pending-publish queue:** a FIFO of instruments plus the latest update for each one.
- **No overtaking:** once anything is pending, new updates go through the queue, so publish order matches compute order.
- **Replace in place:** conflation replaces an instrument's value and **keeps its FIFO slot**. The alternative, moving it to the back, could keep a busy instrument from ever being published.
- **When it flushes:** before and after each ingest batch, and on a 1 ms timer while ingest is idle. Flushing stops at the first failed `try_push`, which preserves order.
- **Bounded:** at most one entry per instrument.
- **AI-initiated change:** `seq` became **per-instrument** instead of global. With per-instrument subscriptions a global sequence would show gaps for every other instrument's updates, so a subscriber could not tell when its own instrument had been conflated.

---

## DD-11: Transcript per session, and CLAUDE.md (prompts #14–#15)

**Context:** I asked whether each milestone needs its own Claude session in order to export its transcript.
**AI's explanation:**
- `/export` always writes the whole session from the start.
- A single session is possible, but long sessions are summarised to make room, and it is not certain the export keeps the original text of summarised parts. A gap would leave the prompt record incomplete.

**AI recommendation (accepted):**
1. Replace `session-01.txt` with a full export covering M0–M1.
2. Start a new session for M2 and later milestones, and export each one as `session-NN.txt` before ending it.
3. Add a `CLAUDE.md`, which every new session loads automatically, restating the process rules (review before commit, word-for-word prompt log, decision records, commit style, verification), so they don't depend on the previous conversation.

**Trade-off:** a new session doesn't remember earlier conversations. This is reduced by keeping all context in the repo (requirements, roadmap, logs, CLAUDE.md).

---

## DD-12: Learnings file imported by CLAUDE.md (prompt #17)

**My requirement:** learnings about architecture, code, the domain and unit tests must be stored "as skill or context" so knowledge builds up over the milestones and is not lost between sessions.
**Options considered by the AI:**
- A **Claude Code skill** (`.claude/skills/…`). A skill loads only when a task seems to match its description, so a lesson could be missed exactly when it matters. Skills suit repeatable procedures more than a growing body of knowledge.
- **The assistant's private memory.** It is not in the repository, interviewers cannot see it, and it is tied to one machine.
- **A file in the repo imported by `CLAUDE.md`** (`@docs/learnings.md`). It is loaded in every session, versioned in git, and readable by reviewers.

**AI recommendation (accepted):** the imported file. Entries are tagged by milestone with a pointer to the evidence (file, FR or DD id). Wrong entries are corrected rather than left to contradict newer ones. Updating it is part of every milestone's definition of done.
**Trade-off:** the file is loaded into every session, so it must stay short. If it grows too large, it can be split by heading into separate imported files.

---

## DD-13: V-3 placement and trailing CR (prompts #19–#20)

**Context:** the M2 plan had two open questions, which the AI asked as follows.
1. **Where does V-3 (source match) go?**
   - *Option A (AI recommendation):* inside `validate()`, with an `expected_source` parameter. The whole stateless rule set is then one pure function, unit-tested in M2, and the feed handler just passes its configured id.
   - *Option B:* a separate check in the feed handler. `validate()` is simpler, but V-3 stays untested until M6.
2. **Should a trailing `\r` be allowed?**
   - *Option A (AI recommendation):* reject it as V-1. §5.1 says lines end in `\n`, and the simulator sends `\n`.
   - *Option B:* strip one trailing `\r`, which is friendlier to hand-typed CRLF input.

**My decision:** "Approved, go with both recommendations": V-3 is inside `validate()`, and a trailing `\r` is rejected as V-1.
**Reflected in:** `include/mda/core/validation.hpp` (`validate(const Quote&, std::string_view expected_source)`), and the parser test cases for `\r` and `\n`.

---

## DD-14: from_chars only, no strtod fallback (prompt #21)

**Context:** in M1 the AI added a toolchain probe for floating-point `std::from_chars`, because libc++ only gained it in version 20. The M2 parser therefore used `from_chars` when available and fell back to `strtod`. To make both paths accept exactly the same input, the fallback needed extra code:
- a pre-check rejecting whitespace, `+` and hex;
- special handling of `ERANGE` for subnormal values;
- a null-terminated copy of the field.

A second test path was also needed.
**AI's original design:** keep both paths, and run the same test table against each.
**My decision:** "Lets use only from_chars api."
**Consequences, as implemented by the AI:**
- **Benefits:** less code, one number grammar, no locale dependence, and no fallback path that GCC 15 never exercises.
- **Cost:** the project no longer builds with a standard library that lacks floating-point `from_chars`, such as libc++ older than 20. `cmake/ToolchainChecks.cmake` turns that into a clear configure-time error with the minimum versions. The target toolchains (GCC 15 with libstdc++, Clang 21 using libstdc++) are unaffected.

**Reflected in:** `src/core/parser.cpp` (`parse_whole<T>`), `include/mda/core/parser.hpp`, `cmake/ToolchainChecks.cmake`, `src/CMakeLists.txt`, the roadmap's M2 row, and the learnings for M1 and M2.

---

## DD-15: Timestamps in BestQuoteUpdate (prompts #27, #29–#31)

**Context:** one `Quote` carries both sides from one source, so `QuoteBook::apply()` emits at most one `BestQuoteUpdate` per quote, even when both best sides change. The requirements put `ts_ns` and `recv_ns` in the update (§6) but do not define them. The AI raised this as open question 1 of the M3 plan, and I asked for more explanation (#29) and for where `recv_ns` comes from (#30).
**Options offered:**
- *Option A (AI recommendation):* both fields come from the triggering quote.
- *Option B:* `ts_ns` is the later timestamp of the best bid's quote and the best offer's quote. `recv_ns` has no natural value.
- *Option C:* separate `bid_ts_ns` and `offer_ts_ns` fields. This changes the struct, the §5.2 wire format and the requirements.

**AI's reasoning:**
- **Option B can go backwards in time.** When the triggering source leaves the best on both sides, the best falls back to older quotes, so B reports an older time than the previous update (case 3 in #29).
- **Option B compares different sources' clocks.**
- **`recv_ns` is already fixed.** §8 has the feed handler stamp it, and §11 carries it end to end for a latency histogram, so it must be the trigger's value. Under A, both fields then describe the same event.
- **Option C is not needed now.** It is useful only for stale-quote expiry, and can be added then.

**My question (#30):** how can `recv_ns` come from the source? Answer: it doesn't. Only `ts_ns` comes from the source. The feed handler stamps `recv_ns` into the `Quote`, and the aggregator copies it from the triggering quote.
**My decision:** "Agree with Option A."
**Consequences:**
- A conflated update carries the timestamps of the latest trigger.
- `ts_ns` is not guaranteed to increase within an instrument's stream, because sources have different clocks. `seq` is the ordering key.

**Reflected in:** the doc comment on `BestQuoteUpdate` in `include/mda/core/quote.hpp`, `QuoteBook::apply` in `src/core/quote_book.cpp`, and the `UpdateCarriesTriggeringTimestamps` test row.

---

## DD-16: Tie-break for the best bid/offer (prompts #27, #31–#35)

**Context:** FR-6 said "ties go to the earliest timestamp, then to the smaller source id". In the M3 plan the AI raised how to read this as open question 2.
**Options offered by the AI:**
- *A (first recommendation):* literal time priority on the stored quote's `ts_ns`.
- *B:* sticky incumbent. The source holding the best keeps it on a tie.
- *C:* arrival priority on `recv_ns`.
- *D (revised recommendation, #32):* per-side time at price. Each side keeps the `ts_ns` at which its price was first shown. Under A, a source loses priority on its bid when only its offer changes. The AI admitted that its earlier analogy for A (an exchange amend loses queue priority) was wrong: only a price change loses priority.

**My decision (#33/#34):** "For aggregator, what does matter is offering the best price. No complexity need to be added for case of tie. in case of tie choose the first source. Thats it. If any issues with this approach, highlight them." This overrode the AI's recommendation (D).
**Issues the AI highlighted:**
- **"First source" has two readings.**
  - (a) The holder keeps the best until a strictly better price arrives (AI recommendation).
  - (b) The first source in scan order. Under (b), a source joining the price takes the best and causes an update with no price change.
- **Sources can differ between runs.** The named source on a tie depends on arrival order across threads. Prices never differ.
- **The M8 end-to-end test** must therefore check prices, not sources, where ties are possible.
- **FR-6 must be amended.**

**My decision (#35):** "Yes lets go with option A. That is if new price is not better, stick to old source in case of tie." That is reading (a). When the holder moves away and several sources tie, the first source seen for the instrument wins (scan order).
**Consequences:**
- No `ts_ns` comparison across sources, so no clock-skew issue.
- No extra state beyond the current best source per side.
- `ts_ns` is still used for V-7 and in the update (DD-15).

**Reflected in:** FR-6, §12 and §14 in `docs/requirements.md`; `QuoteBook` best recomputation in `src/core/quote_book.cpp`; the test rows `NewcomerAtSamePriceDoesNotTakeBest`, `StrictImprovementTakesBest` and `HolderLeavesTieGoesToFirstSeen`.

---

## DD-17: Instrument map in core, first seq is 1 (prompts #27, #35–#36)

**Context:** open questions 3 and 4 of the M3 plan.
**Question 3: where does the FR-8 instrument map live?**
- *3a (AI recommendation):* a thin `QuoteBooks` class in `core` (`unordered_map<string, QuoteBook>`, `apply()` creates the book on the first quote). FR-8 is unit-tested in M3, the M5 aggregator stays wiring only, and only the aggregator thread touches it, because the publisher keeps its own cache (§4).
- *3b:* a map inside `Aggregator` in M5. One class fewer, but FR-8 stays untested until M5.

**Question 4: what is the first `seq`?**
- *4a (AI recommendation):* 1. `seq=0` never appears on the wire, so 0 can mean "never published".
- *4b:* 0. A default-constructed `BestQuoteUpdate` then looks like a real first update.

**My decision:** "agree with QuoteBooks in core and first seq as 1".
**Consequences:** `seq` increases only when an update is emitted (never on a V-7 drop or an unchanged best). A conflated update keeps the `seq` it was given, so subscribers see a gap.
**Reflected in:** `include/mda/core/quote_book.hpp` (`QuoteBooks`, `QuoteBook::seq()`), and the test rows `FirstQuoteCreatesBest` and `SeqIncrementsOnlyOnEmit`, plus the `QuoteBooks` tests.

---

## DD-18: An update is emitted when the best source changes, not only the price (prompts #38–#39)

**Context:** while reviewing `QuoteBook::apply`, I proposed removing the source comparison from the change condition: `changed = first_quote || bid.bid != old_bid_price || offer.offer != old_offer_price`, because "if price changed, best quote is changed".
**AI's analysis:**
- **Evidence.** The AI ran the proposed condition as a temporary change. One row failed: `HolderLeavesSamePriceGoesToOtherSource`.
- **The missed case.** Under DD-16, when the holder leaves a price that another source already shows, the best source changes but the price does not.
- **The consequence.** No update would be sent, so subscribers would keep seeing a `bid_src`/`offer_src` that no longer quotes that price, which breaks FR-7 ("price or source").
- **Options offered:**
  - *Keep the source check (AI recommendation).* It costs two integer comparisons.
  - *Price only.* This requires amending FR-7 and documenting that the published source may be out of date.

**My decision:** "I see our bestQuoteUpdate have bid_src and ask_src. Then keeping them up to date is mandatory. Lets keep it as your original condition. I think in real word these sources might not be requried in BestQuoteUpdate. But for this assignment lets carry on with as it is now."
**Follow-up:** `docs/design.md` (M9) should note that a production feed might not publish sources. Without them, an update could be emitted on price changes only.
**Reflected in:** `src/core/quote_book.cpp` (unchanged condition), the test row `HolderLeavesSamePriceGoesToOtherSource`.

---

## DD-19: Measure AI time and total time; no scope cuts for the budget (prompt #41)

**Context:** the roadmap had a budget guard: if the core build ran over, cut M11, then reduce the reconnect backoff to a single retry. After M3 (about 2 h against 1 h estimated), the AI pointed out that the project was heading to about 10.75 h and that the guard would cut M11.
**My decision:** "You can count the both times - your dev time and total time when I say commit. Do not adjust/drop anything to fit total taken time within 10 hours. Whatever it takes it takes."
**How the AI applied it:**
- **AI time:** the sum of the AI's turns in a milestone, each from the user's prompt to the AI's last message. It is read from the message timestamps in the Claude Code session file.
- **Total time:** wall clock from the milestone's first prompt to the commit approval.
- **M3:** AI time 12 min, total 3 h 28 min. This replaces the ~2 h estimate given in #40.
- **M0–M2:** kept as estimates, because they were recorded before this rule.

**Reflected in:** `docs/time-log.md` (two columns), the budget paragraph in `docs/roadmap.md` §3 (marked "changed in review"), the time-log rule in `CLAUDE.md`, and `docs/learnings.md`.

---

## DD-20: Queue interfaces and behaviour (prompts #45–#46)

**Context:** before writing M4, I asked the AI to document pseudocode and design detail for both queues in the requirements doc so I could review them first (#45). The AI wrote requirements §6.2 with nine open questions.
**Options as the AI presented them, with its recommendation** (word for word from §6.2.3):

| # | Question | Options | AI recommendation |
|---|---|---|---|
| Q1 | How does `pop_batch` report "timed out" versus "closed"? | (a) `PopStatus` enum `{kItems, kTimeout, kClosed}`; (b) return the count, with a separate `closed()` query; (c) `std::optional<std::size_t>` | **(a).** The three outcomes are distinct and the aggregator acts differently on each. With (b) the caller needs a second locked call to tell timeout from closed. |
| Q2 | One `pop_batch` with an optional timeout, or two functions? | (a) `pop_batch(out, max)` and `pop_batch_for(out, max, timeout)`; (b) one function with `std::optional<nanoseconds>` | **(a).** Mirrors `wait` / `wait_for` in the standard library; the blocking call cannot return `kTimeout`. |
| Q3 | What does a producer blocked in `push` get when `close()` is called? | (a) it wakes and returns false, item not enqueued; (b) it stays blocked until there is space, then enqueues | **(a).** Otherwise a producer can stay blocked forever if the consumer has already stopped. In our shutdown order (§7) the feed handlers are joined before `close()`, so no accepted update is lost. |
| Q4 | Where does the publisher's `done` flag live? | (a) in the ring (`close()`/`closed()`), tested in M4; (b) a separate `std::atomic<bool>` in the engine (M5) | **(a).** It is part of the hand-over protocol between the two threads, and the ordering rule above is easier to get wrong than to test in M4. It mirrors the MPSC `close()`. |
| Q5 | Ring storage | (a) `std::unique_ptr<T[]>` of default-constructed slots; (b) raw aligned storage with placement new and manual destruction | **(a).** No manual lifetime management and no raw `new`/`delete`. The cost is that T must be default-constructible, which holds for our element types. |
| Q6 | Cached opposite index in the ring | (a) include `head_cache_`/`tail_cache_`; (b) plain head/tail only | **(a).** About six lines more, and it removes most cross-core cache-line traffic. The correctness argument is the same. |
| Q7 | Wait counters (`waiting_producers()`, `consumer_waiting()`) in the MPSC public interface | (a) keep them, documented as observability (usable later for a "producer blocked" stat); (b) test-only hook (friend class or `#ifdef`); (c) no hook, tests rely on sleeps | **(a).** They make the blocking tests deterministic (§6.2.4) at the cost of one increment on the already-slow blocking path. (c) is flaky and is ruled out by the brief for this milestone. |
| Q8 | MPSC storage | (a) `std::deque<T>` bounded by a count; (b) pre-allocated ring of `T` | **(a).** Simplest; `Quote` holds strings, so per-item allocation happens anyway. (b) is a later optimisation behind the same interface. |
| Q9 | Zero or non-power-of-two capacity | (a) throw `std::invalid_argument` from the constructor; (b) round up to the next power of two | **(a).** Fail fast. The CLI (FR-15) validates the value before constructing the queue, so the user gets a clear message. |

**My decision:** "Reviewed Psedueo code. all looks good. Agreed with all AI recommendations in section 6.2.3 Open questions. go ahead with implementation." (#46)
**Change during implementation (Q5):** clang-tidy (`modernize-avoid-c-arrays`, `cppcoreguidelines-avoid-c-arrays`) flags `std::unique_ptr<T[]>`. The AI used a `std::vector<T>` built once and never resized instead: the same choice (pre-built slots, no manual lifetime), not option (b). `std::vector<bool>` packs bits, so a `static_assert` rejects `SpscRing<bool>`. Flagged to me for review rather than silenced with `NOLINT`.
**Reflected in:** requirements §6.2 (marked decided in review), `include/mda/queue/bounded_mpsc_queue.hpp`, `include/mda/queue/spsc_ring.hpp`, `tests/unit/queue/`.

## DD-21: Aggregator engine split, Stats and shutdown behaviour (prompts #51–#52)

**Context:** as for M4, I asked for the design in the requirements doc before any code (#51): the `Aggregator` and `Stats` interfaces, pseudocode for `process()` and the thread loop including shutdown, the area of each class, and the tests. The AI wrote requirements §6.3 with eight open questions.
**Options as the AI presented them, with its recommendation** (word for word from §6.3.4):

| # | Question | Options | AI recommendation |
|---|---|---|---|
| Q1 | Where does `process(batch)` live? | (a) `AggregatorCore` in `core` (books, pending queue, counters; takes `try_push`) plus a thin `Aggregator` thread in `engine`; (b) one `engine::Aggregator` with a public `process()` that pushes straight into the real ring | **(a).** NFR-6 lists aggregation as core logic. The core stays free of threads and of the `queue` area, like `PendingPublishQueue` in M3. The engine class is left with only the loop and shutdown, which is what its tests cover. |
| Q2 | How is `Stats` made thread-safe? | (a) one shared `Stats` of relaxed atomic counters, grouped by writer on separate cache lines; (b) each component keeps plain counters, and main sums them after the joins; (c) a struct behind a mutex | **(a).** One object passed by reference, no merge code, and tests can read it while threads run. A contended `fetch_add` on `accepted` costs little at about 100k/s. (b) is the upgrade if profiling shows contention. (c) puts a lock on the feed handlers' hot path for no gain. |
| Q3 | Counters beyond the FR-13 list (`processed`, `emitted`, `published`) | (a) add them; (b) only the FR-13 list | **(a).** They give invariants the tests can check (`processed` = quotes pushed, `emitted` = `published` + `conflated`), the M8 end-to-end test can reuse them, and they are useful in the shutdown printout. |
| Q4 | Who closes the ingest queue on `stop()`? | (a) `Aggregator::stop()` closes it, then joins; (b) the caller must close it, and `stop()` only joins | **(a).** The destructor needs it anyway: joining a thread blocked in `pop_batch` on an open queue would hang. The §7 order joins the feed handlers first, so nothing is lost. `Application` may still call `close()` itself; it is idempotent. |
| Q5 | Shutdown flush while the ring stays full | (a) retry with `yield()` until the pending queue is empty, with no limit; (b) give up after a deadline and count the dropped updates | **(a).** §7 keeps the publisher draining until the ring is closed, so this ends within about one publisher tick (1 ms), and at most one update per instrument is pending. (b) would drop updates in a normal shutdown. If the publisher is gone, (a) hangs: a bug in the shutdown order that a test would show as a timeout. |
| Q6 | Explicit flush before each batch | (a) keep it; (b) drop it, because `publish()` already flushes before each update and the after-batch flush covers batches that emit nothing | **(a).** One call, and it matches the wording of §6.1 rule 3 and the §8 diagram. *Honest note:* it cannot be observed from outside, so no test can tell (a) from (b). |
| Q7 | When does the thread start? | (a) an explicit `start()`; (b) in the constructor | **(a).** `Application` (M8) can build every component, then start them from downstream to upstream (publisher, aggregator, feed handlers). Tests can construct without starting. |
| Q8 | An exception escaping the thread (e.g. `std::bad_alloc`) | (a) not caught: `std::terminate`; (b) caught in `run()`, recorded, and the ring closed so the publisher exits | **(a).** The books may be half-updated and cannot be trusted, so failing fast is the honest outcome. Listed in §12 as a known limitation. (b) needs an error channel to main that nothing else uses yet. |

**My decision:** "go ahead and implement the M5" (#52): the design and all eight recommendations accepted unchanged.
**Changes during implementation (made by the AI, flagged for review):**
- `AggregatorCore` is fully header-only (its constructor is inline too), and is explicitly non-copyable and non-movable (clang-tidy `cppcoreguidelines-avoid-const-or-ref-data-members` on the `Stats&` member).
- Two scripted-ring tests were added to the core tests: the mutation check showed that the scenario table with a real ring cannot catch an update that overtakes the pending queue, or a missing after-batch flush (§6.3.5).
- The lifecycle tests are four small named tests instead of a table, because each needs a different set-up.
- `thread_helpers.hpp` moved from `tests/unit/queue/` to `tests/unit/` so the engine tests share it, and gained `spin_until_for` (spin with a deadline that fails the test instead of hanging).
**Reflected in:** requirements §6.3 (marked decided in review), §6 and §6.1 rule 6 and §7 (ring `close()` instead of "`done`"), §12 (Q8); `include/mda/core/stats.hpp`, `include/mda/core/aggregator_core.hpp`, `include/mda/engine/aggregator.hpp`, `src/engine/aggregator.cpp`; `tests/unit/core/aggregator_core_test.cpp`, `tests/unit/engine/aggregator_test.cpp`.

## DD-22: Simulated sources inside the application, no TCP ingestion (prompts #57–#61)

**Context:** asked for the M6 design before code (#57), the AI wrote a first §6.4 with the sources in a separate simulator process (`mda_feed_sim`) connected over loopback TCP. It covered an RAII `Fd`, TCP helpers with non-blocking sockets, a `LineFramer`, feed handlers that reconnect with bounded backoff (FR-3), and twelve open questions. Reviewing it, I asked what was non-blocking in the TCP helpers (#58). Then I dropped the approach.
**My decision (#60, word for word):** "Assignment document has mentioned that sources can be simulated within the application. Lets dump this simulator app and tcp/ip connections to connect it  totally. Lets have one data generator class seeded with seeds to create different streams. Every consumer thread should use it to create synthetic data and push into MPSC queue." It quotes the brief's scope boundary: "Sources may be simulated within the application. External network connectivity, databases, graphical interfaces and production deployment infrastructure are not required. Use synthetic data only."
**Reasoning:** the brief does not require network ingestion. The TCP path added a process, sockets, framing and reconnect logic, with their tests, for no requirement, so the simpler in-process approach keeps complexity low.

**Follow-up questions from the AI (#61), options word for word:**

| Question | Options | AI recommendation | My answer |
|---|---|---|---|
| "You've dropped TCP on the ingest side (simulator → feed handlers). The output side was designed in review (DD-9, FR-9/11/16) as a TCP publisher that clients use with SNAPSHOT and SUBSCRIBE (M7). The brief's scope note ('external network connectivity not required') applies to it as well. What should happen to the publisher?" | "Keep TCP publisher (Recommended)"; "Drop it: in-process consumers"; "Decide later at M7" | Keep it: my change named only the simulator and its connections | **Decide later at M7** |
| "What should the generator give each source thread: text lines in the §5.1 feed format that the thread parses (parse_quote_line, then validate), or Quote structs built directly?" | "Text lines, then parse (Recommended)"; "Quote structs directly" | Text lines: the M2 parser and every rule V-1 to V-6 run in the real pipeline | **Text lines, then parse** |
| "How fast should each simulated source generate quotes?" | "Configurable rate, 0 = max (Recommended)"; "Always as fast as possible" | Configurable rate | **Configurable rate, 0 = max** |
| "The TCP design draft of §6.4 is uncommitted. The M0 learning says to commit the original design before changing it … What should I do with it?" | "Commit draft first (Recommended)"; "Discard it" | Commit the draft first, so git history shows it | **Neither (my own answer):** "Do not add big section about it. As we are discarding it just add brief section and mention it has been dropped and used simpler apporach to keep complexity low." |

The AI read "every consumer thread" as the per-source feed threads, which are the producers on the MPSC queue (the aggregator is its only consumer). It said so before asking.

**The rewritten design's open questions** (word for word from requirements §6.4.5):

| # | Question | Options | AI recommendation |
|---|---|---|---|
| Q1 | How does `stop()` end a push blocked on a full ingest queue? | (a) add `push_for` (timed push) to `BoundedMpscQueue`; the handler retries in `poll_interval` slices and gives up only when stop is requested; (b) keep the blocking `push` and rely on §7: the aggregator is still draining, so the push completes; (c) `stop()` closes the ingest queue | **(a).** Under §7, (a) and (b) behave the same: the push completes. (a) also guarantees that `stop()` and the destructor return when nothing drains the queue (a test with no consumer, or `Application` unwinding after an error), where (b) hangs. (c) would break the other handlers' pushes and take the queue's close away from the shutdown order. Cost: one function in the M4 queue (a change to DD-20's interface) and four queue tests. |
| Q2 | How does `stop()` reach the thread? | (a) an atomic flag checked between lines and in every wait, plus `request_stop()` so all handlers are signalled before any is joined; (b) only `stop()` (flag and join, one handler at a time) | **(a).** With (b), stopping N handlers that are blocked on a full queue takes up to N × 100 ms. `request_stop()` is one line. |
| Q3 | Pacing | (a) 1 ms ticks: lines owed since the start are made in a burst each tick, at most 512 per tick; no catch-up after a backpressure wait; rate 0 = no pacing (your answer in #61); (b) one sleep per line | **(a).** A sleep per line cannot go faster than the sleep's resolution (tens of microseconds), so 100k lines/s (NFR-5) is out of reach. Ticks also keep each `Stats` update per tick, not per line. |
| Q4 | `max_lines` in `FeedConfig` | (a) add it: the handler finishes after N lines (`kFinished`); (b) leave it out: the handler always runs until stopped | **(a).** Tests can then check exact counts against a generator with the same seed, without stopping at a random point. M8's end-to-end test can use it to compare the final view with the expected one. |
| Q5 | Random numbers | (a) `mt19937_64` plus our own bits-to-double mapping; (b) `std::uniform_real_distribution` | **(a).** The engine is specified exactly; the distributions are not, so (b) would give different streams for the same seed under GCC and Clang (libc++). |
| Q6 | Does the generator know the validation rules? | (a) each line carries the `RejectReason` it should get, so `sim` depends on `core`; (b) the generator only writes text | **(a).** The tests can check every generated line against `parse_quote_line` and `validate`, so a wrong invalid line is caught, and the feed-handler tests can compare `Stats::ingest` with the tags exactly. The generator writes quotes, so it is domain code and may depend on `core`. |
| Q7 | Which clock stamps `recv_ns`, and when | (a) `steady_clock`, per line, after validation (the moment the handler has a valid quote: the equivalent of "received and decoded"); (b) `system_clock` | **(a).** `recv_ns` is for latency inside the process (feed handler → publisher, §11), which needs a clock that never jumps. Comparing with the source's `ts_ns` (from `system_clock`, like an exchange's event time) would need (b); it is not a requirement. |
| Q8 | Where does the generator live? | (a) `sim`, a separate area and library with no threads and no I/O; (b) `core` | **(a).** The core holds the production rules. Keeping synthetic data in its own area means a real feed replaces one library and one member of `FeedHandler` (the line source) without touching `core`. |

**Review of the design:** I asked why a `Pacer` was needed when the rate is configurable (#62). The AI explained that the `Pacer` is what applies the configured rate: it turns the rate into "how many lines are due now", so lines can be made in 1 ms bursts. It offered to fold it into one free function. My reply: "No I did not mean by class, I meant by logic. I see the logic of pacer now. Lets go ahead and implement it." (#63). The design and all eight recommendations were accepted unchanged.
**Changes during implementation (made by the AI, flagged for review):**
- ~~`FeedHandler::run()` split into `make_lines`, `handle_line` and `add_to_stats` with a per-tick `Tally` (clang-tidy cognitive complexity).~~ Superseded by the simplification below. The parsed `std::optional` is checked before use (clang-tidy optional access).
- A test added after the mutation run (requirements §6.4.6): `BlockedQuoteSurvivesPushTimeouts`, which has the suite's **one sleep** (50 ms, not for correctness: a correct handler passes whatever its length). A near-base price check was also added; it survives in simpler form as `ValidPricesAreBasePlusOrMinusOffset`.
- No `PrintTo` change was needed in the queue, but the new table rows got an `operator<<` so ctest shows their names.
- §1, §4, §5.1, §6, §7, §8, §9, §10, §11 and §12 of the requirements, the roadmap and the README were updated as listed in §6.4.4. `apps/mda_feed_sim.cpp` and its target were deleted.
**Simplification after the first implementation (#64–#65).** Before committing, I asked: "How we can reduce the complexity for quote generation. I need a managable application which can be reviewed and analyzed easily." (#64). The AI listed four sources of complexity, each with what it costs, a simpler replacement and what would be lost:

| # | Current choice | Simpler replacement (AI) | My decision (#65, word for word) |
|---|---|---|---|
| S1 | `Pacer` with 1 ms ticks, bursts of at most 512, no catch-up after backpressure | Sleep `1 s / rate` after each line (rate 0 = no sleep), rate ≥ 10 lines/s | "Lets drop pacer for now." The AI took this as no pacing at all: no `rate` option, sources run as fast as the queue takes them. A sleep per line can be added back later. |
| S2 | Random walk with mean reversion per instrument | Noise around a fixed price: `mid = base × (1 + 0.001·u)` | "Yes create random prices in simplest way. that is base +/- random offset." |
| S3 | Eight generated invalid kinds (three for V-1) | Six kinds, one per rule | My own variant: "Create a input array of 8 invalid strings and randomly send one of them." |
| S4 | `Stats` added once per tick through a `Tally` | One `handle_line` per line, adding to `Stats` directly | "Yes simplest way for stats for now." |

**AI recommendation:** all four (S1–S4). It would keep the seed per source, the tag on each line, `push_for`, the hand-made random-number mapping and `max_lines`.
**Result:** the generator is a fixed table of eight invalid lines (`{src}` replaced by the source id; the V-3 line uses the reserved id `SPOOF`) and a two-line price formula. `FeedHandler::run()` is a five-line loop. `Pacer` and its tests are deleted, and `rate` leaves `FeedConfig` and the §10 CLI. Q3 in requirements §6.4.5 is struck through and marked changed in review. Lines over 256 bytes are no longer generated; the M2 parser tests cover that limit.
**Reflected in:** requirements §6.4 (decided in review; the dropped TCP design is summarised in one paragraph) and the sections above; `include/mda/queue/bounded_mpsc_queue.hpp`, `include/mda/sim/quote_generator.hpp`, `src/sim/quote_generator.cpp`, `include/mda/engine/feed_handler.hpp`, `src/engine/feed_handler.cpp`; `tests/unit/sim/`, `tests/unit/engine/feed_handler_test.cpp`, `tests/unit/queue/bounded_mpsc_queue_test.cpp`.

## DD-23: The publisher keeps TCP, in its simplest form (prompts #71–#74)

**Context:** DD-22 moved the sources in-process and left the publisher open ("Decide later at M7"). For M7, I asked for the options for how consumers get the aggregated view before any design (#71).

**Options offered (#71, summarised from the AI's answer):**

| Option | Code / tests | Interview | M8 |
|---|---|---|---|
| (a) TCP publisher as specified: `net` area (RAII `Fd`, listen/accept, non-blocking sockets), command parser, `poll` loop with per-client input framing, subscription set and 1 MiB output buffer | ~550–700 / ~500 lines; the slow-client test depends on kernel buffer sizes | non-blocking I/O, `poll`, partial writes, protocol design; the largest and most Linux-detailed piece; reverses the DD-22 reasoning | spawn the process, find the port, SIGINT, `waitpid`; `nc` demo |
| (b1) In-process: cache plus `snapshot()`, `subscribe(instrument, callback)` called on the publisher thread | ~120 lines | — | — |
| (b2) In-process: cache plus `snapshot()`, `subscribe()` returning a bounded queue per subscriber, pre-loaded with the image; `push_for(…, 0)`, cut off when full | ~150–200 / ~300 lines, all deterministic; no bad-command test | fan-out, slow-consumer isolation; no sockets | `Application` in the test process; `--print` demo |
| (c) (b2) now, a TCP adapter later as an extension | as (b2) | as (b2) plus a story for "expose it over the network" | as (b2) |

(b1) was described as: a slow callback stalls the publisher and the other subscribers, there is no way to say "slow" without timing, and calling `subscribe` inside a callback deadlocks.
**AI recommendation (#71):** (b2): consistent with DD-22 and the brief, covers every requested test but the bad command deterministically, meets FR-11 by reusing the M4/M6 queue, about a third of (a)'s code.

**My follow-up questions:**
- "but in b1 & b2 how output would be published? Is it going in log for each client? How it would be shown which client is receiving what updates?" (#72). The AI explained that in (b) a client is code in the process. Tests assert on the queue. The application would need demo clients (`--client NAME=INSTR,...`), each a thread printing `NAME BBO,...` to stdout. It flagged that with unpaced sources a stdout printer would be cut off as slow within milliseconds, so a per-source rate would be needed. It noted that with TCP each `nc` window is visibly one client.
- "How TCP solution can be written in simplest way?" (#73). The AI sketched a lean TCP publisher: one thread and one `poll` loop, **no output buffer per client** (one non-blocking `send` per line; a send that would block or is partial disconnects the client, so the kernel's send buffer is the slow-client limit), an input line buffer per client, a pure command parser in `core`, and a `net` area of an RAII `Fd` plus `listen_tcp`. Estimate ~270 lines of code and ~350 of tests (against ~180 and ~300 for (b2)). Tests are ordered by the protocol (`OK SUBSCRIBE`) and run on port 0. M8 can drive `Application` in the test process over TCP, and the demo is `nc`, with no demo-client code.
  **Revised AI recommendation (#73):** this simplest TCP version over (b2): only about 90 lines more, it keeps the specification, the bad-command test and the `nc` demo, and it saves the demo clients (b) would need in M8. The cost is FR-11's wording: the kernel's buffer replaces the 1 MiB limit.

**My decision (#74, word for word):** "Go with the simplest TCP version, write the design"
**Reasoning:** the AI's analysis in #72–#73: in-process consumers would need their own demo-client code to make the output visible, so the lean TCP version is barely larger, and it keeps the specified protocol and the `nc` demo.

**The design's open questions** (word for word from requirements §6.5.5):

| # | Question | Options | AI recommendation |
|---|---|---|---|
| Q1 | How does `stop()` end the thread? | (a) the loop ends by itself when the ring is closed and drained. `stop()` also sets a flag, which ends the loop only if the ring is not closed (`c ? n == 0 : s`); (b) `stop()` only joins, and the loop ends only on closed and drained | **(a).** In the §7 order both behave the same: everything is drained. (b) hangs `stop()` and the destructor whenever the ring is never closed (a test without an aggregator, or `Application` unwinding after an error). It is the same reason as `push_for` in DD-22 Q1. |
| Q2 | Odd input lines | (a) strip one trailing `\r`; ignore empty lines; a client that sends more than 64 bytes without `\n` is disconnected; (b) treat all of them as `ERR bad command` and keep reading | **(a).** `nc` sends a blank line when you press Enter twice, and telnet ends lines with `\r\n`, so both would get errors under (b). A 64-byte line cannot be a valid command, and discarding up to the next `\n` would need resynchronisation code. |
| Q3 | Which instrument ids does a command accept? | (a) the V-2 rule, through a new public `is_valid_id()` that `validate()` also uses; (b) any non-empty word | **(a).** The same rule on both sides. `SUBSCRIBE EUR/USD` gets `ERR bad command` instead of a subscription that can never receive data. Commands are case-sensitive, with exactly one space, as §5.2 writes them. |
| Q4 | `SUBSCRIBE` twice to the same instrument | (a) idempotent: `OK` and the image again, but one stream (subscriptions are a set); (b) `ERR already subscribed` | **(a).** No new reply in the protocol, and a client can use it to get the image again. |
| Q5 | What does the latest-view cache hold? | (a) the formatted `BBO` line per instrument; (b) the `BestQuoteUpdate` | **(a).** The cache is used only to send that line (`SNAPSHOT`, the image after `SUBSCRIBE`). Each update is formatted once and the same string is sent to every subscriber. |
| Q6 | Finding an instrument's subscribers | (a) scan every client's set for each update; (b) an index `instrument → clients` | **(a).** A handful of clients in this application; (b) must be kept in step when clients go. It is the upgrade if there are many clients. |
| Q7 | Demo with unpaced sources (DD-22) | (a) decide in M8: the sources generate as fast as the aggregator takes them, so an `nc` printing to a terminal is likely to be disconnected as slow; a per-source rate (one sleep per line) would fix it; (b) do something in M7 | **(a).** It is a property of the sources and the demo, not of the publisher. The publisher's behaviour is correct as designed: a client that cannot keep up is cut off. |

I asked what BBO stands for (#75): best bid and offer.
**My decision (#76, word for word):** "Approve the design, go ahead and implement M7. Lets add the sleep to control the rate in feedhandlers so nc clients can survive."
So Q1–Q6 were accepted, and **Q7 was overridden**: the rate is added in M7, not deferred to M8. It is the "sleep `1 s / rate` per line" replacement the AI had offered for the `Pacer` in #64, which I had then dropped "for now" (DD-22 S1). `FeedConfig::lines_per_second`, 0 = unpaced; `--rate` in §10 (parsed in M8).

**Changes during implementation (made by the AI, flagged for review):**
- **Two test bugs, found by the first run:** two tests sent their fence `SNAPSHOT` straight after `try_push`, so the publisher could answer it before draining the updates. Fixed by waiting for `received` (`push_and_wait`) first. The publisher was right; the tests broke the rule stated at the top of their own file.
- **`CommandsSplitAndJoined` made deterministic after the mutation run:** the planned version (one command over two plain sends) did not catch a discarded input tail, because the kernel merged the halves. Now one send ends mid-line, and its reply proves the publisher has read that chunk before the rest is sent.
- The test client sets `TCP_NODELAY` (Nagle held the second half of a split command back for 40 ms).
- clang-tidy: test bodies moved into `ask`/`reads`/`push_paced` helpers that return `AssertionResult` or `bool` (cognitive complexity); `NOLINT`s with reasons for `reinterpret_cast` to `sockaddr*` and the vararg `fcntl` in a test.
- The publisher reads its clients before accepting new ones in each pass, so the `pollfd` array matches `clients_` by index (the pseudocode had accept first).
- Mutation results: 17 mutations, 15 caught. One is not caught (the `closed()`-after-drain race, 300 runs). One is an equivalent mutation (the `drained == 0` condition is redundant when `closed()` is read before an unbounded drain).

**Reflected in:** requirements §6.5 (decided in review), §5.2, §6.4.3, §4, §10; FR-9 (127.0.0.1), FR-11 (slow-client limit), FR-13, §7 and §8 diagrams, §12 (changed in review); roadmap layout, M7 row and demo; `include/mda/core/protocol.hpp`, `src/core/protocol.cpp`, `include/mda/core/validation.hpp` (`is_valid_id`), `include/mda/net/`, `src/net/tcp.cpp`, `include/mda/engine/publisher.hpp`, `src/engine/publisher.cpp`, `include/mda/core/stats.hpp`, `FeedConfig::lines_per_second`; tests in `tests/unit/core/protocol_test.cpp`, `tests/unit/net/tcp_test.cpp`, `tests/unit/engine/publisher_test.cpp`, `tests/unit/test_client.hpp`, `FeedHandlerTest.RateSpacesLinesOut`.

## DD-24: Application wiring, signals and shutdown (prompt #82)

**Context:** M8 wires the M4–M7 components into the process. I asked for a short design (§6.6), all open questions in one batch with recommendations as defaults, and approval before code (#82).

**The design's open questions** (word for word from requirements §6.6.3):

| # | Question | Options | AI recommendation |
|---|---|---|---|
| Q1 | Where does the signal code live? | (a) in `main`, about 10 lines, covered by the process test; (b) an RAII `ShutdownSignals` class in `engine` that blocks in its constructor and restores the mask in its destructor | **(a).** Only one place blocks signals, and the process never needs the old mask back. |
| Q2 | `--listen 0` | (a) allowed: the kernel picks a free port, and `main` prints the bound port in its readiness line; (b) rejected as a bad port | **(a).** The process test needs it to avoid fixed ports, and the readiness line tells it when SIGINT is safe. |
| Q3 | How a test reads the final view | (a) `QuoteBook::current()` in `core` plus `Application::books()` after `stop()`; (b) a `SNAPSHOT` per instrument before stopping | **(a).** (b) races with the feeds still running, and after `stop()` there is no publisher to ask. |
| Q4 | Option syntax | (a) `--name value` only, each option at most once, unknown options and stray words are errors, lists are comma-separated with no empty or duplicate items, ids must pass V-2, numbers parse fully with `from_chars`; (b) also accept `--name=value` | **(a).** One form, simplest to table-test. |
| Q5 | Required options and defaults | (a) `--sources` and `--instruments` required; the rest default as in §10 (`--listen 9000`, `--invalid-ratio 0.01`, `--seed 42`, `--rate 0`, 65536 / 16384, `--max-lines 0`); (b) defaults for the lists too (`SRC_A,SRC_B` / `EURUSD,GBPUSD`) | **(a).** §10 writes them as required, and FR-15 names "no sources" as bad configuration. |
| Q6 | Exit codes | (a) 0 after a clean shutdown or `--help`; 2 for a bad command line (with usage); 1 for a start-up failure (port busy, an id the generator rejects); (b) 1 for every failure | **(a).** The usual convention, and the process test can tell the two failures apart. |
| Q7 | Stats output | (a) `format_stats` in `core` returns `name value` lines (`accepted 1234`, `rejected.ids 3`, ... `slow_clients 0`), `main` prints them to stdout; messages go to stderr; (b) one summary line | **(a).** Easy to read and to `grep` in the process test. |
| Q8 | All feeds finish (`--max-lines`) before any signal | (a) keep running and serving clients until SIGINT/SIGTERM; (b) shut down by itself | **(a).** One way to stop. `--max-lines` exists for tests, which stop the application themselves. |

**My decision (#83, word for word):** "Approve the design with all recommendations, go ahead and implement M8"
All eight recommendations accepted.

**Changes during implementation (made by the AI, flagged for review):**
- `QuoteBook::current()` rebuilds the image from the stored quotes plus two new fields (the trigger's `ts_ns` and `recv_ns`), not by keeping a copy of the last update, which would add string copies on the hot path. `apply()` now builds its update with the same `make_update()`.
- Three tests added after the mutation run (`SecondSignalDuringShutdownIsIgnored`, `Signals/SigintUnderLoad`, `StopBeforeFeedsFinish/TinyQueues`); the process test checks that the printed counters balance.
- The mutation run showed that three ordering mutations are equivalent: the §7 order is defence in depth (requirements §6.6.5).

**Reflected in:** requirements §6.6 (decided in review), §10; `include/mda/core/cli.hpp`, `src/core/cli.cpp`, `src/core/stats.cpp`, `QuoteBook::current()`, `include/mda/engine/application.hpp`, `src/engine/application.cpp`, `apps/mda_aggregator.cpp`; tests in `tests/unit/core/cli_test.cpp`, `tests/unit/engine/application_test.cpp`, `tests/e2e/process_test.cpp`; README.

## DD-25: Making the BBO computation visible (prompts #91–#92)

**Context:** after the M8 demo I asked how to see that the BBO is computed correctly, "Like a debug log with all bids, all asks and best bid and best ask" (#91).

**Options offered:**

| # | Question | Options | AI recommendation |
|---|---|---|---|
| Q1 | Where does the visibility come from? | (a) an optional book log written by the aggregator thread after each applied quote, formatted by a pure `format_book(const QuoteBook&)` in `core`; (b) a `BOOK <instrument>` client command (the publisher would need every source's quote, so the aggregator would publish whole books and the protocol would change); (c) a log of accepted quotes plus an offline checker that replays them | **(a).** Only the aggregator owns the per-source quotes (§4), so it is the one place where the whole book is known without copying it to another thread. About 60 lines plus tests. |
| Q2 | Which events are logged? | (a) every applied quote, marked `changed`, `unchanged` or `out_of_order`; (b) only quotes that change the best | **(a).** The unchanged ones are what explains `accepted` > `emitted` (#89), and `out_of_order` shows V-7. |
| Q3 | Where does it go? | (a) a file given by `--book-log PATH`, off by default; (b) stderr | **(a).** It keeps the stats on stdout and the messages on stderr readable, and a file write rarely blocks. It is still I/O on the aggregator thread, which NFR-4 rules out for normal running, so it is a debug option for use with `--rate`. |
| Q4 | When? | (a) now, as a small M8 follow-up before M9 (code, tests, its own commits); (b) in M11 (extensions) | **(a).** It also helps the M9 design document and the interview demo. |

**My decision (#92, word for word):** "yes go ahead with your all four recommendations."
All four recommendations accepted.

**Changes during implementation (made by the AI, flagged for review):** `set_book_log(std::ostream&)` is a method called before `start()`, not a constructor parameter, so the aggregator's constructor stays `noexcept`. The logged best is `QuoteBook::current()` (the image last emitted), so an `unchanged` or `out_of_order` line shows the best that is still in force.

**Reflected in:** FR-17, requirements §6.7 and §10; `include/mda/core/book_log.hpp`, `src/core/book_log.cpp`, `QuoteBook::quotes()`, `AggregatorCore::set_book_observer`, `Aggregator::set_book_log`, `AppConfig::book_log`, `Application`; tests in `tests/unit/core/book_log_test.cpp`, `tests/unit/core/aggregator_core_test.cpp`, `tests/unit/core/cli_test.cpp`, `tests/unit/engine/application_test.cpp`, `tests/e2e/process_test.cpp`; README.

## DD-26: Design document outline and scope (prompts #98–#99)

**Context:** for M9 I asked for an outline of `docs/design.md` and the README changes, with all open questions in one batch, before any writing (#98).

**The open questions** (word for word from the AI's outline; each recommendation was the default):

| # | Question | AI recommendation |
|---|---|---|
| 1 | Diagrams: copy only the §1 flowchart and link §7 and §8? | Yes. |
| 2 | DD-5 (the pipeline vs per-instrument locks vs sharding): add it to §5 even though your list leaves it out? | Yes. It's the first thing an interviewer will ask about. |
| 3 | Mutation results: one summary row per milestone (count, caught, survivors and why), linking to §6.3.5, §6.5.6 and §6.6.5? | Yes, summary only. |
| 4 | Open concerns: list only those still open and drop the ones later resolved (for example "TCP undecided" and "no nc demo yet")? Keep the awkward ones, such as most demo books being crossed and the two unexplained intermittent mutation-run failures? | Yes to both. |
| 5 | Stale text elsewhere: the requirements header ("design.md (M6) will cover…", "Status: draft for review"), the outdated §13 time estimate (struck through and marked "changed in review"), and roadmap §2, which leaves out `tests/unit/net`. Fix them in M9 as one small `docs:` commit? | Yes. |
| 6 | Real captured output: run the release binary once and paste 2–3 real `BBO` lines and one book-log line into the README and design.md? | Yes. Every sample will be real, none made up. |
| 7 | Clean-clone check: run all four presets (debug, release, asan, tsan) from a fresh clone in the scratchpad, rather than only debug? | All four, run in the background. |
| 8 | Time breakdown: link to docs/time-log.md and don't repeat it in design.md? | Link only. |
| 9 | Learnings: add M9 learnings only if something is actually learned, rather than adding one just to tick the box? | Yes. |

**My decision (#99, word for word):** "Write docs/design.md and the README changes and Add two more sectons or adjust follwowing two points in some revelant section for design doc - 1. Add Big O notation complexity for end to end for 1 tick which create BBO with and without Pending Quotes to publish. 2. Add Minimum latency in end to end flow because of blocking call with timeout."
All nine defaults accepted, plus two new sections (design.md §4 and §5).

**A suggestion that came out of the latency section (not implemented):** the 1 ms publisher `poll` is on every update's path, because the SPSC ring has no file descriptor, so an update waits 0–1 ms for the publisher. That probably breaks NFR-5's p99 target (unmeasured). **Options:** (a) an `eventfd` the aggregator writes when it pushes into an empty ring, polled with the clients (one system call per burst on the aggregator's path); (b) busy-poll the ring on a dedicated core; (c) a shorter timeout (more idle wake-ups, same shape). **AI recommendation:** (a), if latency matters. For this milestone, document it and change no code ("No new code", #98). Recorded in design.md §5 and §12.

**Reflected in:** `docs/design.md`, `README.md`, requirements header and §13, roadmap §2.

## DD-27: Self-review scope, findings and latency points (prompts #108–#113)

**Context:** M10 reviews the whole codebase at `m9` as a peer review (brief §9–§10). The latency points were to be raised, not implemented (#104, #108).

**The plan's open questions** (each AI recommendation was the default): (1) blocking = incorrect behaviour, data loss, race or UB, a leak, a broken FR/NFR or CLAUDE.md rule; non-blocking = everything else. (2) A PR-style verdict. (3) `/code-review medium --max-findings all`, test code included. (4) clang-tidy on every `.cpp` plus the release preset. (5) tsan ×20 if under ~30 min. (6) Re-run the two M8 mutations 20× logging the failing test. (7) The `closed()`-after-drain race: (a) accept as a known gap, or (b) a helper templated on the ring plus a scripted-ring test; recommended (b). (8) Fix the requirements wording with the "changed in review" convention. (9) The latency section as design.md §13, this DD. (10) One `fix:` commit per fix with its test. (11) No new full mutation run.

**My decision (#109):** "approved, go with all your defaults. do not run tsan 20 times. Just do it 3 times. you have already regress it. I want this phase to be medium effort over all. Like finish it in 15 minutes or so. Its just assignment not the code to release in production." Q6 was not run as planned: the gate failure found the flaky test directly.

**Then (#113):** "Do not do any code changes as review summary is added." So none of A1–A4 is applied, design.md §13 is not written, and the review summary is the record of the findings and latency points.

**Latency points and the AI's recommendation for each** (causes, gains and costs in [docs/review-summary.md §6](../docs/review-summary.md#6-latency-points-not-implemented)):

| # | Point | AI recommendation |
|---|---|---|
| L1 | 1 ms publisher `poll`, no ring wake-up | Do first: `eventfd` on empty → non-empty |
| L2 | No `TCP_NODELAY` on accepted sockets | Do with L1 |
| L3 | 1 ms aggregator flush timeout | Leave (only when the ring is full) |
| L4 | `std::string` ids | Later, after measurement |
| L5 | `format_bbo` for every update | Later, after measurement |
| L6 | One `send` per subscriber, client scan | When client counts grow |
| L7 | Ingest mutex | Measure first; N SPSC rings rather than a lock-free MPSC |
| L8 | `notify_one` on every push | Probably not worth it |
| L9 | Timer slack on `poll` | Stopgap only, if L1 is not done |
| L10 | Thread pinning / busy-poll | Production only |
| L11 | Book-log I/O | None (debug only) |
| L12 | Two clock reads per line | None (negligible) |

**My decision:** document only (#104, #113). NFR-5 stays unmeasured.

**Reflected in:** `docs/review-summary.md`, review log M10.

## DD-28: Skip M11, go to submission (prompt #113)

**Context:** after M10, roadmap M11 (optional extensions: stale-quote expiry, latency histogram, benchmark) was next, "only within budget". The time spent is already well past the brief's 8–10 h (time log), and the brief says "do not exceed the suggested effort simply to add optional features" (§8).

**My decision (#113):** "Lets do M12 in this session itself." M11 is not done; its items are listed as next steps.

**Reflected in:** roadmap §3, time log, README "Submission status".

## DD-29: Simulated sources never produce crossed books (prompts #117–#118)

**Context:** after submission, the user asked to fix the crossed prices in the simplest way (#117). Requirements §2 (V-5 note) decided that a book crossed across sources is published and flagged, not suppressed, and that is unchanged. The problem was the data: each source's bid was drawn within ±0.1% of the base price with a spread of 0.01%, so almost every demo book was crossed (design.md §11 listed it as a known gap).

**Options offered:**
1. Offset ±0.01%, spread 0.03%: the spread is more than twice the offset, so no source's bid can exceed another's offer. The demo is never crossed; the flag stays covered by the unit tests that build crossed books by hand. **(Recommended.)**
2. Spread about 1.5× the offset: occasional crossed books, so the flag shows up live, but about 10–15% of books with three sources.

Not offered as simplest: a shared per-instrument price across sources (state shared between generator threads).

**AI recommendation:** option 1: two constants, no code path changes, realistic (EURUSD 1.0000/1.0003), and a test can assert it for every line.

**Tag:** the AI recommended a new tag `submission-final-2` rather than moving `submission-final`, which was already pushed (moving it rewrites a published ref).

**My decision (#118):** "yes go ahead, tag submission-final-2".

**Consequence found in implementation:** the narrower offset leaves about 200 possible bids per instrument at 6 decimals, so `DifferentSeedsDifferentStreams` (which required zero equal lines between two seeds) failed with one equal line in 200; it now allows at most 5.

**Reflected in:** `src/sim/quote_generator.cpp`, `tests/unit/sim/quote_generator_test.cpp`, requirements §6.4.1 and §6.4.6, design.md §1 and §11, README demo output.

## DD-30: `--crossed-pct` to produce crossed books on demand (prompts #119–#120)

**Context:** after DD-29 the simulated books are never crossed, so the `crossed` flag is not seen in a demo. The user asked for a command-line option, 1–100, for the probability of crossed prices, and asked for a proposal first (#119).

**AI proposal (#119):** `--crossed-pct N`, default 0. With chance N% a valid line quotes away from the market, its bid above every normal offer. Same plumbing as `--invalid-ratio`; no change in `core`, `engine` logic or the publisher. The random number is drawn only when N > 0, so the default stream is unchanged. N is a per-line chance: a crossing quote stays in the book until that source requotes the instrument, so with three sources N = 1 gives about 3% crossed books. Rejected as not simple: an exact share of crossed books (it needs state shared by the generator threads).

**Options offered:** "`--crossed-pct` as a whole number from 0 to 100, as you described", or "`--crossed-ratio` from 0 to 1, which matches the existing `--invalid-ratio`".

**My decision (#120):** "yes, use --crossed-pct 0-100, go ahead and this is fine - gives roughly 3% crossed books, not 1%, to keep it simple."

**Changed during implementation (AI, flagged to the user):** with every crossing quote shifted up, N = 100 shifts all sources together and nothing crosses. Even-numbered sources now cross above (centre base × 1.0006, bid ≥ base × 1.0005 > every normal offer ≤ base × 1.0004) and odd-numbered sources below (offer ≤ base × 0.9995 < every normal bid ≥ base × 0.9999). Any crossing quote then crosses a normal one, and one above crosses one below. With a single source nothing can cross, as before.

**Measured** (three sources, two instruments, about 59 000 book-log lines each): N = 1 → 2.4% of books crossed, 10 → 26.8%, 50 → 88.2%, 100 → 99.9%.

**Reflected in:** `src/core/cli.cpp`, `src/engine/application.cpp`, `FeedConfig`, `QuoteGenerator`; tests in `cli_test`, `quote_generator_test`, `application_test`; requirements §6.4 and §10, design.md §1 and §11, README.
