# CLAUDE.md

Take-home assignment: a C++17 market data aggregator. The interview will examine the commit history and the AI-usage records as closely as the code, so the **process rules below are as important as the code**.

## Where things are
- `docs/requirements.md`: **the specification**. Requirement IDs (FR-n, NFR-n, V-n) are stable: never renumber them. A removed requirement is struck through and marked "removed in review".
- `docs/roadmap.md`: milestones M0–M12, the checkpoint ritual, and the budget guard. Check `git tag` to see which milestones are finished.
- `docs/time-log.md`: time spent per milestone. Add a row when the user approves the milestone's commit, with two measured times (DD-19):
  - **AI time:** the sum of the AI's turns in the milestone, each from the user's prompt to the AI's last message. Take it from the timestamps in the Claude Code session file (`~/.claude/projects/<project>/<session>.jsonl`).
  - **Total time:** wall clock from the milestone's first prompt to the user's commit approval, including review and breaks.
  - Never cut or adjust scope to fit the 8–10 h budget. Record the time actually taken.
- `docs/learnings.md`: lessons collected across milestones. Imported below, so it is always loaded.
- `ai-usage/`: the AI-usage records the brief requires (see below).

## Accumulated learnings (always loaded)
@docs/learnings.md

**Keep it growing.** Whenever something is learned about the architecture, the code or C++, the market-data domain, unit testing, or tooling and process, add it to `docs/learnings.md` straight away, under the right heading, tagged with the milestone. Follow the rules at the top of that file. At the end of every milestone, review the session for learnings not yet recorded and add them **before** the `docs(ai-usage)` commit. Updating learnings is part of the definition of done.

## Working rules
1. **One milestone at a time.** Implement it, verify it, summarise it for the user, and **commit only after the user approves**. Never start the next milestone without being asked.
2. **When a decision is the user's to make** (architecture, scope, behaviour), ask; don't assume.
3. **Never push, and never tag, without the user's approval.**

## AI-usage records (update them during the session, not afterwards)
- `ai-usage/prompt-log.md`: append **every** user prompt **word for word**, numbered after the last entry. This includes answers to questions, comments given when rejecting an edit, and plan approvals. Each entry: `### #N — date — topic`, the prompt as a quote, an **AI response** summary, and an **Outcome** (accepted / modified / rejected / abandoned / failed).
- `ai-usage/design-decisions.md`: for every design or process suggestion (DD-n), record the options offered (word for word when offered as a choice), the AI's recommendation and reasoning, the user's decision and reasoning, and where it is reflected. Record overridden suggestions too.
- `ai-usage/review-log.md`: one section per milestone: what the AI produced, how it was checked, changes and rejections with reasons, open concerns. Do not claim the user did something they did not do.
- `ai-usage/transcripts/session-NN.txt`: the user runs `/export` at the end of a session. Before committing, check the file for personal data (email addresses, `/home/...` paths, account or organization ids) and remove any found. Also check that every prompt in it appears in the prompt log.
- Never write personal data (email, account ids) into any committed file.

## Commits
- Conventional Commits: `feat:`, `fix:`, `test:`, `build:`, `refactor:`, `docs:`, `chore:`, `docs(ai-usage):`.
- Small logical commits for the code, then a **separate** `docs(ai-usage): record MN` commit, then tag `mN` (with approval).
- Never squash or rewrite history.
- End every commit message with `Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>`.

## Build and verify
```bash
cmake --preset debug && cmake --build --preset debug && ctest --preset debug
# The same with asan and tsan. Every concurrency change must pass tsan.
CXX=clang++ cmake -S . -B build/clang -G Ninja && cmake --build build/clang   # build with Clang as well
clang-format --dry-run --Werror $(git ls-files '*.cpp' '*.hpp')
clang-tidy -p build/debug <changed .cpp files>
```
A milestone is done only when the build has no warnings (`-Werror`), all presets pass, formatting is clean, and `docs/learnings.md` has been updated.

## Code conventions
- C++17 only; no compiler extensions. Namespace `mda`. Headers in `include/mda/<area>/`, sources in `src/<area>/`. The areas are `core`, `queue`, `net`, `engine` and `sim` (roadmap §2).
- `core` and `queue` do no I/O and start no threads. Only `engine` combines threads, queues and the network.
- Use RAII for every resource (threads, fds). No raw `new`/`delete`. Every thread is joined in `stop()` or in the destructor.
- Tests use GoogleTest under `tests/unit`, `tests/integration` and `tests/e2e`. Prefer table-driven tests for rules and edge cases.
- Mermaid diagrams: no `;` inside message text (it breaks parsing).
