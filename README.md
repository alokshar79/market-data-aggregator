# market-data-aggregator

A C++17 market data aggregation service. Feed handlers generate quotes from several simulated sources inside the application. A single aggregator thread keeps the latest valid quote for each source and instrument and computes the best bid and offer for each instrument. A publisher serves the result to clients over TCP on 127.0.0.1 (`SNAPSHOT <instrument>`, `SUBSCRIBE <instrument>`).

> **Status:** submitted (milestones M0–M10 and M12; the optional M11 was skipped, DD-28). See [Submission status](#submission-status) for what is incomplete and the next steps.

## Prerequisites

| Tool | Tested with | Notes |
|---|---|---|
| Linux | Ubuntu (WSL2), kernel 6.x | Uses POSIX sockets, `poll` and `sigwait` |
| C++17 compiler | GCC 15.2, Clang 21.1 | The standard library must parse doubles with `std::from_chars` (libstdc++ ≥ 11, libc++ ≥ 20); configuration stops with a message if not |
| CMake | 4.2 (≥ 3.25 required for the presets) | |
| Ninja | 1.13 | Generator used by the presets |
| Internet access on first configure | | Downloads GoogleTest 1.15.2 (pinned, SHA-256 checked) |
| `nc` (netcat) | | Only for the demo |
| clang-format, clang-tidy | 21.1 | Optional, for formatting and static analysis |

## Build and test

```bash
cmake --preset debug             # configure into build/debug
cmake --build --preset debug     # build
ctest --preset debug             # run all tests (410)
```

| Preset | Purpose |
|---|---|
| `debug` | Day-to-day development |
| `release` | Optimised build for running the demo |
| `asan` | Debug + AddressSanitizer (with leak detection) + UndefinedBehaviorSanitizer |
| `tsan` | RelWithDebInfo + ThreadSanitizer (use it for all concurrency tests) |

Every preset uses the same three commands with a different name, for example `cmake --preset tsan && cmake --build --preset tsan && ctest --preset tsan`. Each test has a 120 s timeout.

To build with Clang instead of GCC, use a separate build directory:
```bash
CXX=clang++ cmake -S . -B build/clang -G Ninja && cmake --build build/clang
```

## Run

```bash
cmake --preset release && cmake --build --preset release
./build/release/apps/mda_aggregator --sources SRC_A,SRC_B,SRC_C --instruments EURUSD,GBPUSD \
    --rate 2 --listen 9000
```
It prints `listening on 127.0.0.1:9000` once it is ready. `--help` lists every option ([requirements §10](docs/requirements.md#10-configuration-cli)). `--rate` is lines per second per source; `--rate 0` (the default) runs the sources as fast as the aggregator takes them, which a terminal `nc` cannot keep up with, so it is disconnected as a slow client (FR-11).

By default the simulated books are never crossed. To see crossed books (`crossed=1`), add `--crossed-pct N` (0–100): each valid line then quotes away from the market with chance N% (DD-30). It is a per-line chance, so the share of crossed books is higher, about 2–3% at `--crossed-pct 1` and 27% at 10 with three sources:
```bash
./build/release/apps/mda_aggregator --sources SRC_A,SRC_B,SRC_C --instruments EURUSD,GBPUSD \
    --rate 2 --listen 9000 --crossed-pct 10
```

### The `nc` demo

In other terminals:
```bash
nc localhost 9000      # then type: SNAPSHOT EURUSD
nc localhost 9000      # then type: SUBSCRIBE GBPUSD   (streams until you disconnect)
```
Output from a real run (`--rate 2`; lines starting with `>` are what was typed):
```
> SNAPSHOT EURUSD
BBO,11,EURUSD,1.00005,SRC_A,1.00021,SRC_C,0,1797372593318188965
> SNAPSHOT USDJPY
ERR unknown USDJPY
> HELLO
ERR bad command
> SUBSCRIBE GBPUSD
OK SUBSCRIBE GBPUSD
BBO,10,GBPUSD,1.250077,SRC_B,1.250281,SRC_A,0,1797372594818874900
BBO,11,GBPUSD,1.250093,SRC_C,1.250281,SRC_A,0,1797372595319121561
BBO,12,GBPUSD,1.25012,SRC_B,1.250281,SRC_A,0,1797372595819283981
```
A `BBO` line is `seq,instrument,bid,bid_src,offer,offer_src,crossed,ts_ns` ([requirements §5.2](docs/requirements.md#52-publisher-protocol-client--publisher)). The first line after `OK` is the current image. `seq` counts per instrument; a gap means updates were conflated. `crossed=1` means the best bid from one source is above the best offer from another: valid, and flagged rather than hidden. By default the simulated sources never produce it: their spread is wider than the gap between any two sources' bids (DD-29). Add `--crossed-pct N` (0–100) to have each valid line quote away from the market with chance N% (DD-30). That is per line, not per book: with three sources, `--crossed-pct 1` crosses about 2–3% of books, 10 about 27%, 100 nearly all.

Ctrl-C (SIGINT) or SIGTERM shuts down cleanly and prints the final counters on stdout:
```
accepted 42
rejected.format 0
...
processed 42
out_of_order 0
emitted 35
published 35
conflated 0
clients 4
slow_clients 0
received 35
```

### The book log

`--book-log book.log` writes one line after every applied quote: every source's bid/ask for the instrument, the resulting best, and whether the quote `changed` the best, left it `unchanged` or was `out_of_order` (FR-17). From the same run:
```
seq=2 EURUSD changed by SRC_B | SRC_C 0.999908/1.000208 | SRC_B 0.999906/1.000206 | best bid 0.999908 SRC_C, best ask 1.000206 SRC_B
seq=3 EURUSD changed by SRC_C | SRC_C 0.999912/1.000212 | SRC_B 0.999906/1.000206 | best bid 0.999912 SRC_C, best ask 1.000206 SRC_B
```
It is written by the aggregator thread, so it slows the pipeline: use it with `--rate`.

### Exit codes

| Code | When |
|---|---|
| 0 | Clean shutdown after SIGINT/SIGTERM, or `--help` |
| 1 | Start-up failure: port in use, a source id the generator rejects, a book log that cannot be opened |
| 2 | Bad command line (the message and the usage text go to stderr) |

## Code quality

```bash
clang-format --dry-run --Werror $(git ls-files '*.cpp' '*.hpp')   # formatting check
clang-tidy -p build/debug $(git ls-files '*.cpp')                   # static analysis
```
All targets compile with `-Wall -Wextra -Wpedantic -Werror`.

## Repository layout

| Path | Content |
|---|---|
| `include/mda/`, `src/` | The libraries: `mda_core`, `mda_queue`, `mda_sim`, `mda_net`, `mda_engine` |
| `apps/` | The `mda_aggregator` executable |
| `tests/` | GoogleTest suites: `mda_tests` (unit and in-process end-to-end) and `mda_e2e_tests` (runs the `mda_aggregator` binary) |
| `cmake/` | Sanitizer options and toolchain checks |
| `docs/` | Design, requirements, roadmap, self-review summary, learnings and time log |
| `ai-usage/` | AI usage records (prompts, decisions, reviews, transcripts) |

## Where to read next

- [docs/design.md](docs/design.md): architecture, concurrency model, decisions and alternatives, testing, limitations.
- [docs/requirements.md](docs/requirements.md): the specification (FR/NFR/V ids, protocols, diagrams).
- [ai-usage/](ai-usage/README.md): how AI was used: every prompt, every design decision, the review of each milestone, transcripts.
- [docs/review-summary.md](docs/review-summary.md): the self-review (M10): findings classified as blocking or not, rejected findings, latency points.
- [docs/time-log.md](docs/time-log.md): time spent per milestone.

## Submission status

**Core requirements (brief §2): all met.** Multiple concurrent simulated sources and instruments; latest valid quote per source and instrument; best bid and offer; a TCP consumer interface; validation rules V-1…V-7 documented in [requirements §2.2](docs/requirements.md#22-validation-rules); thread safety, RAII and clean shutdown; 410 automated tests under debug, asan and tsan.

**Optional extensions (brief §3):** out-of-order updates, async consumers and backpressure are done; stale-quote expiry and benchmarking are not (design.md §10). Logging is limited to the stats printout and the book log.

**Known issues found in the self-review, not fixed** ([docs/review-summary.md](docs/review-summary.md); none blocking):
- `Signals.ExitsZeroAndPrintsStats` can fail on a heavily loaded machine: the test may signal before any quote is accepted (A1). The binary is correct; the test needs to wait for a first `BBO` line.
- Two sentences in the requirements overstate the design (A2, A3); design.md states the correct position.
- The publisher drops half-closed clients, spins if `accept` hits the fd limit, and does not cap subscriptions (D1–D3).

**Next steps, in order:**
1. Fix the flaky test (A1) and the two requirement sentences (A2, A3).
2. Latency: an `eventfd` wake-up for the publish ring and `TCP_NODELAY` on client sockets (L1, L2), then a benchmark to measure NFR-5, which is still unmeasured.
3. Stale-quote expiry: an injected clock, a TTL check in the best-price scan and an idle timer in the aggregator (requirements §11).
4. The deferred publisher robustness items (D1–D3) and the remaining latency points, each after a measurement (DD-27).

**Time:** about 8–10 h was the brief's estimate; the time actually taken, per milestone, is in [docs/time-log.md](docs/time-log.md) (no scope was cut to fit the budget, DD-19).

**Final submission commit:** the commit tagged `submission-final-4` (after submission: crossed demo books fixed, DD-29, `--crossed-pct` added, DD-30, and the README updated for both). `submission-final` marks the first submission.
