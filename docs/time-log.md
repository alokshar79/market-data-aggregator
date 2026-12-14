# Time log

Time spent per milestone. From M3 onward two times are measured from the Claude Code session file timestamps (DD-19):
- **AI time:** the sum of the AI's turns, each from the user's prompt to the AI's last message.
- **Total time:** wall clock from the milestone's first prompt to the user's commit approval. It includes reviewing AI output, discussion and breaks.

M0–M2 were recorded before this rule, as one estimate of total time. No scope is cut to fit the 8–10 h budget (DD-19).

| Milestone | Date | AI time | Total time | Notes |
|---|---|---|---|---|
| M0: planning, requirements, AI-usage setup | 2026-12-11 → 12 | — | ~1.5 h (est.) | Reading the brief; roadmap; requirements doc and review; design change to the queue-based architecture; setting up the AI-usage records |
| M1: build skeleton | 2026-12-12 | — | ~0.5 h (est.) | CMake, presets, GoogleTest, sanitizers, format/tidy config, README |
| M2: domain types, line parser, validation | 2026-12-13 | — | ~0.75 h (est.) | Plan and approval; `Quote`/`BestQuoteUpdate`; parser (first with a `strtod` fallback, then `from_chars` only); V-2…V-6; table-driven tests; sanitizers, Clang, tidy fixes |
| M3: QuoteBook and PendingPublishQueue | 2026-12-13 | 12 min (implementation 6 min) | 3 h 28 min (16:29 → 19:57 UTC) | Plan; four open questions discussed one by one (DD-15 to DD-17, FR-6 amended); `QuoteBook`, `QuoteBooks`, `PendingPublishQueue`; scenario-table and queue tests; mutation check; presets, Clang, format, tidy; review of `QuoteBook::apply` (DD-18) |
| M4: queues | 2026-12-14 | 15 min (design 2 min, implementation 12 min) | 2 h 38 min (10:57 → 13:35 UTC) | Design and pseudocode in requirements §6.2 first, reviewed by the user (DD-20); `BoundedMpscQueue`, `SpscRing`; blocking, stress and table tests; tidy-driven test restructuring; four mutation runs; all presets, Clang, format, tidy |
| M5: aggregator engine | 2026-12-14 | 19 min (design 5 min, implementation 14 min) | 3 h 34 min (13:42 → 17:16 UTC) | Design and pseudocode in requirements §6.3 first, approved unchanged (DD-21); `Stats`, `AggregatorCore`, `Aggregator`, `mda_engine`; scenario table, threaded tests; seven mutation runs, two of which led to scripted-ring tests; one test bug (counter read too early); all presets, Clang, format, tidy |
| M6: simulated sources and feed handler | 2026-12-14 | ~42 min (design 11 min, implementation and simplification 31 min; the 7 min I spent answering the AI's questions is excluded; the commit turn is measured up to the time-log commit) | 4 h 52 min (17:39:50 → 22:31:37 UTC) | TCP ingest design (simulator process, sockets, reconnect) written, then dropped in review for in-process sources (DD-22); design rewritten and approved; first implementation with a `Pacer`, a mean-reverting walk and batched stats; simplified at my request (no pacing, base ± offset, eight fixed invalid lines, per-line stats); `push_for`, `QuoteGenerator`, `FeedHandler`; tests; two mutation runs; all presets, Clang, format, tidy |
| **Total so far** | | | **~17.3 h** | Brief's budget: 8–10 h (no scope cut to fit it, DD-19) |
