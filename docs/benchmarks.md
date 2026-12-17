# Benchmarks and performance tools

How the numbers in the [README](../README.md#performance) are produced. Every measurement,
with its command, build and machine, is logged in [design.md](design.md); the plan and
acceptance criteria are in [performance-plan.md](performance-plan.md).

## Live matching benchmark (`ob_benchmark`)

`ob_benchmark` replays a deterministic synthetic stream of limit adds, cancels and modifies.
Always measure a **Release** build (the program prints a warning if it is not optimized).

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j --target ob_benchmark
./build/ob_benchmark                                   # 1,000,000 ops, seed 20261214
./build/ob_benchmark --orders 5000000 --seed 1 --sample-every 10
```

| Flag | Meaning | Default |
| --- | --- | --- |
| `--orders N` | total operations (adds + cancels + modifies) | 1,000,000 |
| `--seed S` | `std::mt19937_64` seed | 20261214 |
| `--sample-every K` | time every K-th operation in the latency run | 1 (every op) |
| `--max-ns-per-op X` | regression guard: exit 4 if the throughput run's mean is above X ns | off |

**Workload.** Prices are integer ticks clamped to 99,000..101,000 (starting mid 100,000); new
order quantities are 1..100. Intended mix: 45% adds (20% of them priced 0..4 ticks through the
opposite best so they trade, the rest 0..49 ticks behind it so they rest), 30% cancels, 25%
modifies split evenly between quantity decrease, quantity increase (+1..50) and a 1..10 tick
price change. The generator runs its own copy of the book so every cancel and modify targets
an order that is still resting (fills included); the realised counts are printed.

**What is timed.** Workload generation, random numbers, printing and percentile sorting are
all outside the timed regions. After one untimed warm-up pass, a throughput run times the whole
loop with one clock read at each end, and a separate latency run reads `steady_clock` right
before and after each sampled call. The workload is the same on any compiler (no
`std::uniform_int_distribution`). Results and limitations are in
[design.md](design.md). This is **not** an ITCH replay.

## Replay options for performance

| Option (`ob_itch_replay`, and `ob_replay_bench` where it applies) | What it does |
| --- | --- |
| raw `.itch` input (no flag) | Every tool accepts a plain, decompressed file. It is detected by content (gzip starts with `1f 8b`), not by name, and read with `read()` |
| `--reader-thread` | runs gunzip (or the file reads) on a second thread that hands 1 MiB chunks to the replay. The results are identical. Opt-in |
| `--validate-all` | decodes and checks every message, as Stage 2 did. By default, `--ticker` skips other stocks' messages after checking their length, so a bad field inside one is no longer reported as a decode error |
| `--timing` | adds a phase breakdown (decompression, decode, header-only skips, routing + book), sampled per-message latency percentiles by type, the inflate library, and peak memory |
| `--sample-every N` | with `--timing`, times every Nth message (default 64) |

```bash
# Fastest: decompress once (8.25 GB), then replay the raw file
gunzip -k data/12302019.NASDAQ_ITCH50.gz
./build/ob_itch_replay data/12302019.NASDAQ_ITCH50 --ticker AAPL --date 2019-12-30 --reader-thread

# Straight from the .gz, with a phase breakdown
./build/ob_itch_replay data/12302019.NASDAQ_ITCH50.gz --ticker AAPL --reader-thread --timing
```

**zlib-ng (optional).** CMake uses it automatically when it is installed (`-DOB_INFLATE=auto`,
the default). `-DOB_INFLATE=zlib` or `-DOB_INFLATE=zlib-ng` forces a choice. Without it,
everything still works with plain zlib. See the [README](../README.md#quick-start).

## `ob_replay_bench`: in-memory replay benchmark

```bash
./build/ob_replay_bench data/12302019.NASDAQ_ITCH50.gz --all-symbols --frames 20000000 --runs 5
./build/ob_replay_bench data/12302019.NASDAQ_ITCH50.gz --ticker AAPL --sample-every 64
./build/ob_replay_bench data/12302019.NASDAQ_ITCH50.gz --decode-only
```

It loads N messages into memory once (no gunzip and no disk in the timed part), then does one
warm-up and R timed replays. It checks that every run produced the same counts before it
reports a median. It also counts heap allocations during each timed replay (through a replaced
`operator new`), including how many happened while it replayed the second half. That number
is 0 for AAPL and for the synthetic day. `--max-ns-per-frame X` and `--max-late-allocs N` make
it exit 4 when a limit is broken.

## CI performance guard

CI has no market data, so `ob_itch_synth` writes a deterministic synthetic ITCH day instead:
K stocks, an opening book per stock, then random adds, deletes, cancels, executions and
replaces.

- **On every push**, the `perf-guard` job (Release) replays 4M messages in memory three ways
  (one ticker, all symbols, decode only), and runs `ob_benchmark`.
- **Time limits** are about 4x the development machine's numbers, so a slow shared runner
  does not fail the job. They catch only gross regressions.
- **The allocation limit is exact (0)**, because allocation counts don't depend on the
  machine. ctest runs the same allocation check in every build, sanitizers included.

```bash
./build/ob_itch_synth synth.itch --frames 4000000 --stocks 200 --seed 1
./build/ob_replay_bench synth.itch --ticker SYN0 --runs 5 --max-ns-per-frame 80 --max-late-allocs 0
```
