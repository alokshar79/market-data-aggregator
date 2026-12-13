# Time log

Approximate time spent per milestone. It includes reviewing AI output and writing up decisions, not just coding.

| Milestone | Date | Time | Notes |
|---|---|---|---|
| M0: planning, requirements, AI-usage setup | 2026-12-11 → 12 | ~1.5 h | Reading the brief; roadmap; requirements doc and review; design change to the queue-based architecture; setting up the AI-usage records |
| M1: build skeleton | 2026-12-12 | ~0.5 h | CMake, presets, GoogleTest, sanitizers, format/tidy config, README |
| M2: domain types, line parser, validation | 2026-12-13 | ~0.75 h | Plan and approval; `Quote`/`BestQuoteUpdate`; parser (first with a `strtod` fallback, then `from_chars` only); V-2…V-6; table-driven tests; sanitizers, Clang, tidy fixes |
| M3: QuoteBook and PendingPublishQueue | 2026-12-13 | ~2.0 h | Plan; four open questions discussed one by one (DD-15 to DD-17, FR-6 amended); `QuoteBook`, `QuoteBooks`, `PendingPublishQueue`; scenario-table and queue tests; mutation check; presets, Clang, format, tidy; review of `QuoteBook::apply` (DD-18) |
| **Total so far** | | **~4.75 h** | Budget: 8–10 h |
