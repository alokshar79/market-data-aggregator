# market-data-aggregator

A C++17 market data aggregation service. Feed handlers generate quotes from several simulated sources inside the application. A single aggregator thread keeps the latest valid quote for each source and instrument and computes the best bid and offer for each instrument. A publisher serves the result to clients over TCP on 127.0.0.1 (`SNAPSHOT <instrument>`, `SUBSCRIBE <instrument>`).

> **Status:** in development (milestone M1, build skeleton). See [docs/roadmap.md](docs/roadmap.md) for the plan and [docs/requirements.md](docs/requirements.md) for the specification.

## Prerequisites

| Tool | Tested with | Notes |
|---|---|---|
| Linux | Ubuntu (WSL2), kernel 6.x | Uses POSIX sockets, `poll` and `sigwait` |
| C++17 compiler | GCC 15.2, Clang 21.1 | |
| CMake | 4.2 (≥ 3.25 required for the presets) | |
| Ninja | 1.13 | Generator used by the presets |
| Internet access on first configure | | Downloads GoogleTest 1.15.2 (pinned, SHA-256 checked) |
| clang-format, clang-tidy | 21.1 | Optional, for formatting and static analysis |

## Build and test

```bash
cmake --preset debug             # configure into build/debug
cmake --build --preset debug     # build
ctest --preset debug             # run all tests
```

| Preset | Purpose |
|---|---|
| `debug` | Day-to-day development |
| `release` | Optimised build for running the demo and benchmarks |
| `asan` | Debug + AddressSanitizer + UndefinedBehaviorSanitizer |
| `tsan` | RelWithDebInfo + ThreadSanitizer (use it for all concurrency tests) |

Every preset uses the same three commands with a different name, for example `cmake --preset tsan && cmake --build --preset tsan && ctest --preset tsan`.

To build with Clang instead of GCC, set the compiler in a fresh build directory:
```bash
CXX=clang++ cmake --preset debug --fresh
```

## Run

```bash
./build/release/apps/mda_aggregator --sources SRC_A,SRC_B,SRC_C --instruments EURUSD,GBPUSD \
    --rate 2 --listen 9000
```
It prints `listening on 127.0.0.1:9000` once it is ready. In other terminals:
```bash
nc localhost 9000      # then type: SNAPSHOT EURUSD
nc localhost 9000      # then type: SUBSCRIBE GBPUSD   (streams BBO lines until you disconnect)
```
Ctrl-C (SIGINT) or SIGTERM shuts down cleanly: the final stats are printed on stdout and the exit code is 0. A bad command line exits with 2 and the usage text; a start-up failure (such as a busy port) exits with 1. `--help` lists every option (requirements §10). To see how each best bid and ask is computed, add `--book-log book.log`: after every quote it writes every source's bid/ask and the resulting best, marked `changed`, `unchanged` or `out_of_order` (FR-17). It slows the aggregator, so use it with `--rate`. `--rate 0` (the default) runs the sources as fast as the aggregator takes them, which a terminal `nc` cannot keep up with, so it is disconnected as a slow client (FR-11).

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
| `docs/` | Requirements, roadmap, design and time log |
| `ai-usage/` | AI usage records (prompts, decisions, reviews, transcripts) |
