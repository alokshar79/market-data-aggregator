# AI usage

This directory records how AI was used while building this project, as Section 7 of the assignment requires.

## Tools and models

| Tool | Model | Used for |
|---|---|---|
| Claude Code (VS Code extension) | Claude Opus 5.5 (`claude-opus-5-5`) | Requirements analysis, planning, design, implementation, tests, review, documentation |

No other AI tools have been used so far. If any are used later, they will be added here and their prompts recorded by hand in `prompt-log.md`.

## What is recorded

| File | Content |
|---|---|
| [prompt-log.md](prompt-log.md) | Every prompt and follow-up instruction I gave, word for word and in order, with a short summary of each AI response and what happened to it (accepted, modified, rejected or abandoned). |
| [design-decisions.md](design-decisions.md) | Every design or process suggestion the AI made: the options it offered (word for word where offered as a choice), its recommendation and reasoning, what I decided and why. Includes the suggestions I overrode. |
| [review-log.md](review-log.md) | For each milestone: what the AI produced, how I checked it, and what I changed or rejected, and why. |
| [transcripts/](transcripts/) | Full conversation transcripts, exported with Claude Code's `/export` command (plain text) at the end of each milestone. Personal data is removed before they are committed. |

## How the recording is done

1. Prompts are copied into `prompt-log.md` as the work happens, word for word.
2. At the end of each milestone, the conversation is exported with `/export` and checked for personal data (e-mail addresses, local paths, account identifiers). Any that remain are removed, and the result is saved in `transcripts/`.
3. The prompt log and review log are committed separately from the code (`docs(ai-usage): …`). Each milestone is tagged (`m0`, `m1`, …).

## Recording limitations

- The hidden system prompts and context that Claude Code injects automatically (environment details, tool definitions) are not included.
- A tool action stopped by the AI tool's own safety system leaves no output in the transcript. Where that happened, the prompt log says so.
- An interrupted step, such as a cancelled approval dialog, appears only as an error line.
- Large tool outputs in the transcripts may be cut short, and binary content (such as the assignment PDF the AI read) is left out.
- `/export` collapses tool calls into one-line summaries ("Ran 1 shell command (ctrl+o to expand)"). The exact commands, file contents and outputs are therefore **not** in the transcripts. What they produced can be seen in the commits, and anything notable is described in the prompt log.
- `/export` writes the whole session so far. A transcript exported in the middle of a session is a snapshot: `session-01.txt` stops at the start of M1, and the next export will include it.

## How AI output is reviewed

- The AI produces one milestone at a time. Nothing is committed until I have read the diff.
- Code must build with warnings treated as errors, pass all tests, and from the concurrency milestone onward also pass the ThreadSanitizer and AddressSanitizer builds.
- I check every design decision against the brief. Suggestions I disagree with are rejected or changed, and recorded in `review-log.md` with the reason.
