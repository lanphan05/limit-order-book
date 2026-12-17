# Low-latency limit order book

[![CI](https://github.com/lanphan05/limit-order-book/actions/workflows/ci.yml/badge.svg)](https://github.com/lanphan05/limit-order-book/actions/workflows/ci.yml)
![C++20](https://img.shields.io/badge/C%2B%2B-20-blue.svg)
![CMake](https://img.shields.io/badge/build-CMake-informational.svg)

**A price-time priority limit order book in C++20 that rebuilds real Nasdaq order books from a
full day of TotalView-ITCH 5.0 data, with measured, regression-tested performance.**

## Contents

- [Highlights](#highlights)
- [Features](#features)
- [Architecture](#architecture)
- [Quick start](#quick-start)
- [Performance](#performance)
- [Design decisions](#design-decisions)
- [Testing](#testing)
- [Limitations and further work](#limitations-and-further-work)
- [Repository layout](#repository-layout)

## Highlights

- **Real market data.** Replays all 268.7 million messages of the Nasdaq sample day
  (30 Dec 2019) and rebuilds any stock's book. On AAPL, all 1,512,179 order events apply with
  0 reference errors and 0 invariant violations, and the book is never crossed.
- **Fast.** A full AAPL day replays in **6.5 s** from the decompressed file and **26 s**
  straight from the `.gz`. The first working version took 51.6 s from the `.gz`.
- **Allocation-free in steady state.** Once the books have grown, replaying a message makes
  no heap allocation. A benchmark proves it on every run, and CI enforces it.
- **Tested.** 200 unit and integration tests, a full-day real-data test, ASan/UBSan and
  ThreadSanitizer builds, and a CI performance guard on every push.

All numbers are measured, not estimated. See [Performance](#performance) for the machine and
method.

## Features

| Piece | Status |
| --- | --- |
| CMake + GoogleTest + clang-format + GitHub Actions CI (Debug, ASan/UBSan, TSan) | ✅ |
| `Order`, `Trade`, integer-tick prices | ✅ |
| Book: sorted price-level arrays, pooled intrusive FIFO per level, flat hash index | ✅ |
| `add_limit`, `add_market`, `cancel`, `best_bid/ask`, `volume_at` | ✅ |
| `modify`: a quantity decrease keeps priority; a price change or quantity increase re-queues and may trade | ✅ |
| 200 passing tests (unit, synthetic ITCH scenarios) + an opt-in real-data AAPL test | ✅ |
| Synthetic matching benchmark (`ob_benchmark`): throughput + p50/p99/p99.9 latency | ✅ |
| Stage 1: ITCH 5.0 streaming decoder (`.gz` or raw) + message counter (`ob_itch_stats`) | ✅ |
| Stage 2: rebuild one symbol's book, or all of them, from ITCH (`ob_itch_replay`), with snapshots to CSV | ✅ |
| Stage 3: zlib-ng, reader thread, raw-file input, header-first filtering ([numbers](#performance)) | ✅ |
| Stage 3: in-memory replay benchmark (`ob_replay_bench`), latency by message type | ✅ |
| Stage 3: no per-message heap allocation, checked by allocation guards in ctest | ✅ |
| Stage 3: CI performance guard on a synthetic ITCH day (`ob_itch_synth`) | ✅ |
| Parallel all-symbols replay (one thread per group of stocks) | ⬜ planned |

## Architecture

```
  ITCH file (.gz or raw)
        |
        v
  Streaming reader      GzipFileSource (zlib / zlib-ng) or RawFileSource, optional reader
  itch_stream.hpp       thread; FrameReader splits the 2-byte-length BinaryFILE framing
        |
        v
  ITCH parser           decode(): bytes -> typed message (std::variant), bounds-checked,
  itch.hpp              never throws
        |
        v
  Stock filter          market-wide messages first; route by 16-bit stock locate; skip other
  stock_filter.hpp      stocks from the header alone            <-->  SymbolDirectory
        |                                                              (ticker <-> locate)
        v
  Replay engine         A/F/E/C/X/D/U -> OrderBook calls; statistics, problems, trading state
  replay_engine.hpp
        |
        v
  OrderBook             price-time priority; live matching and passive replay calls;
  order_book.hpp        knows nothing about ITCH
```

The CMake targets follow the same boundaries: `orderbook` depends on nothing, `itch` never
sees the book, and only `itch_replay` links the two. The replay pipeline, the ITCH message
mapping and the stock-locate rules are described in [docs/itch-replay.md](docs/itch-replay.md).

## Quick start

**Requirements:** CMake 3.20+, a C++20 compiler (GCC 11+, Clang 14+ or Apple Clang 15+) and
zlib. GoogleTest is downloaded on the first configure. [zlib-ng](https://github.com/zlib-ng/zlib-ng)
is optional: when installed (`brew install zlib-ng`), CMake uses it and gunzip gets about
27% faster.

```bash
# Build and test
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure

# Get the sample day (3.3 GB): see docs/itch-replay.md for how to verify it
mkdir -p data && curl -fL --retry 5 -C - -o data/12302019.NASDAQ_ITCH50.gz \
  "https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/12302019.NASDAQ_ITCH50.gz"

# Rebuild AAPL's book, with snapshots at the open, midday and the close
./build/ob_itch_replay data/12302019.NASDAQ_ITCH50.gz --ticker AAPL --reader-thread \
    --snapshot-times "09:30,12:00,16:00" --output snapshots.csv

# Fastest: decompress once (8.25 GB), then replay the raw file
gunzip -k data/12302019.NASDAQ_ITCH50.gz
./build/ob_itch_replay data/12302019.NASDAQ_ITCH50 --ticker AAPL --date 2019-12-30

# Every stock in its own book, with a per-symbol summary
./build/ob_itch_replay data/12302019.NASDAQ_ITCH50 --all-symbols --date 2019-12-30 --summary-csv all.csv
```

`ob_itch_replay --help` lists every option. The most useful ones:

| Option | What it does |
| --- | --- |
| `--ticker SYM` / `--all-symbols` | one stock, or every stock in its own book |
| `--snapshot-times LIST`, `--depth N`, `--output FILE` | book snapshots at exchange times, N levels per side, written to CSV |
| `--reader-thread` | decompress (or read) on a second thread; identical results |
| `--timing` | phase breakdown, latency percentiles by message type, peak memory |
| `--validate-all` | fully decode every message, not only the selected stock's |
| `--strict` | stop at the first malformed message or book problem (exit 2) |

Sanitizer builds: add `-DOB_SANITIZE=ON` (ASan/UBSan) or `-DOB_TSAN=ON` (ThreadSanitizer) to
a Debug configure.

## Performance

Measured on an Ubuntu 22.04 arm64 VM (4 vCPUs, 3.9 GB RAM, GCC 11.4, Release builds). The VM
is noisy, so only back-to-back runs are compared. A range is the spread of repeated runs.
Every output is byte-identical before and after.

| Workload (30 Dec 2019 Nasdaq file) | Before (stage 2) | After (stage 3) | Change |
| --- | --- | --- | --- |
| AAPL, full day from the `.gz` | 51.6 s (zlib) | 25.8 to 28.1 s (zlib-ng, `--reader-thread`) | about 2x faster |
| AAPL, full day from the raw `.itch` file | not measured | 6.5 to 6.7 s (`--reader-thread`) | |
| AAPL, first 48M messages, raw file | 10.83 s | 1.27 s | 8.5x faster |
| All symbols, first 48M messages, raw file | 38.42 s, 299 MB | 12.26 s, 277 MB | 3.1x faster |
| All symbols, 20M messages in memory (`ob_replay_bench`) | 8.79 s | 4.82 s | 1.8x faster |
| AAPL, 20M messages in memory, `--validate-all` vs default | 0.726 s | 0.228 s | 3.2x faster |
| `ob_benchmark` (live matching), throughput | 10.86 M ops/s | 17.25 M ops/s | 1.6x |
| `ob_benchmark`, p99 latency | 291 ns | 209 ns | |

The last two rows are the synthetic live-matching benchmark, not ITCH.

Per-message latency on AAPL, sampled on every message:
- **Applying a message to the book:** p50 85 ns, p99 799 ns.
- **Skipping another stock's message:** p50 41 ns.

Both figures include one clock read of about 41 ns.

**What made the difference:**

- **Input.** zlib-ng, a reader thread that overlaps gunzip with the replay, and raw-file input.
- **Header-first filtering.** About 99% of the day's messages belong to other stocks. They
  are skipped after an 11-byte header read, without a full decode.
- **Data structures.** Sorted level arrays, pooled intrusive order queues and a flat hash
  index replace `std::map`, `std::list` and `std::unordered_map`.
- **No per-message allocation.** A counting allocator found one per-order allocation hiding in
  the end-of-run check, and it was removed.

[docs/benchmarks.md](docs/benchmarks.md) explains the tools (`ob_benchmark`,
`ob_replay_bench`, `ob_itch_synth`) and the CI guard. [docs/design.md](docs/design.md) logs
every step with its command and raw numbers.

## Design decisions

- **Integer-tick prices**, never `double`, so comparisons and keys are exact.
- **Sorted level arrays, best price at the back.** Most activity is near the top of the
  book, so a level is usually found by scanning the last few entries, with binary search as
  the fallback. A price-indexed array would not fit ITCH's price range.
- **Pooled intrusive FIFO per level.** Order nodes live in one pool and link by index. Time
  priority is append at the back and fill from the front. Freed nodes are reused, so a busy
  book stops allocating.
- **Flat open-addressing index** (order id to pool node) for O(1) cancel, execute and replace.
- **Two APIs on one book.** Live matching (`add_limit`, `add_market`, `modify`) decides trades;
  replay (`add_resting`, `reduce`, `cancel`, `replace`) applies what the exchange reported and
  never matches.
- **Errors are values.** Replay problems come back as an explicit `ReplayResult`, and nothing
  in the replay path throws. Without `--strict`, one pass audits a whole day.
- **Opt-in behaviour changes.** Every performance feature either keeps outputs byte-identical
  or sits behind a flag.

The first version used the textbook structures (`std::map`, `std::list`,
`std::unordered_map`) on purpose, as a measured baseline.

## Testing

```bash
ctest --test-dir build --output-on-failure                               # no data needed
ITCH_DATA_FILE=data/12302019.NASDAQ_ITCH50.gz ./build/itch_data_tests   # full AAPL day
```

- **Unit tests** for every book operation, decoder path and replay rule.
- **Synthetic ITCH scenarios:** fixed message sequences with hand-checked final books, run
  through the whole pipeline.
- **Real-data test:** replays the full AAPL day and checks symbol resolution, clean decoding,
  invariants, zero reference errors, snapshots, reproducibility and the recorded statistics
  (7 of 7 pass; it skips when the file is absent).
- **Guards:** allocation checks in ctest, and a CI `perf-guard` job with loose time limits.

CI runs Debug, ASan/UBSan and ThreadSanitizer builds, plus the Release performance guard.
[docs/testing.md](docs/testing.md) maps each behaviour to its tests, and explains why internal
consistency is not proof of historical accuracy.

## Limitations and further work

- **No external validation.** Results are internally consistent and reproducible, but they
  have not been compared with an independent record of Nasdaq's book.
- **One trading day per run.** Stock locates are only valid within a day.
- **Auctions are not modelled.** Opening and closing crosses arrive as trade messages and do
  not change the book.
- **All-symbols replay is single-threaded.** A parallel mode (stocks sharded across worker
  threads) is planned.
- **`--all-symbols` exits 2 on this file**, because a few books cross briefly during regular
  hours. That is reported, not hidden.
- **Snapshots are O(n).** Cached per-level and per-side totals would make them O(depth).

## Repository layout

```
include/orderbook/types.hpp       Price, Quantity, OrderId, Side, Order, Trade
include/orderbook/order_book.hpp  OrderBook interface + design notes
src/order_book.cpp                Matching engine
apps/demo.cpp                     Small walkthrough executable
include/orderbook/itch.hpp        ITCH 5.0 message structs, big-endian reader, decode()
include/orderbook/itch_stream.hpp Gzip/raw/memory byte sources + BinaryFILE frame reader
include/orderbook/itch_stats.hpp  One-pass counter: per-type counts, directory, ticker checks
include/orderbook/symbol_directory.hpp  Ticker <-> stock locate for one trading day
include/orderbook/stock_filter.hpp     Stock Filter: SingleStockFilter, AllStocksFilter, FeedState
include/orderbook/replay_engine.hpp    Replay Engine: ITCH message -> OrderBook call (adapter)
include/orderbook/itch_replay.hpp      replay(): drives reader -> parser -> filter -> engine
include/orderbook/book_snapshot.hpp    BookSnapshot: capture, CSV export, trading date
src/itch*.cpp                     Their implementations (library `itch`, links zlib)
apps/benchmark.cpp                Synthetic throughput/latency benchmark (ob_benchmark)
apps/itch_stats.cpp               ITCH message counter (ob_itch_stats)
apps/itch_replay.cpp              ITCH book rebuild, one ticker or all (ob_itch_replay)
apps/itch_directory.cpp           Symbol -> stock locate listing (ob_itch_directory)
apps/replay_bench.cpp             In-memory ITCH replay benchmark (ob_replay_bench)
include/orderbook/replay_timing.hpp  TimedSource, LatencyHistogram, ReplayTiming (--timing)
include/orderbook/threaded_source.hpp  ThreadedSource: gunzip on a second thread (--reader-thread)
tests/order_book_test.cpp         Matching engine tests (limit, market, cancel, modify)
tests/itch_test.cpp               Decoder tests on hand-built binary fixtures
tests/itch_replay_test.cpp        Replay tests (message -> book mapping, priority, problems)
tests/symbol_directory_test.cpp   SymbolDirectory tests (conflicts, clear, per-day reset)
tests/stock_filter_test.cpp       End-to-end stock filtering (isolation, directory edge cases)
tests/book_snapshot_test.cpp      Snapshot fields, CSV, trading date, snapshot timing
tests/replay_scenarios_test.cpp   Synthetic ITCH sequences with hand-checked final books
tests/replay_timing_test.cpp      Measurement tools; timing never changes a replay
tests/threaded_source_test.cpp    Reader thread: same bytes, errors and replay as without it
tests/itch_data_test.cpp          Real AAPL day from the Nasdaq file (skips without it)
tests/itch_fixtures.hpp           Shared ITCH binary fixture builders
tests/itch_synth.cpp              Synthetic ITCH day generator for benchmarks and CI (ob_itch_synth)
.github/workflows/ci.yml          Build + test: plain, ASan/UBSan, ThreadSanitizer; perf-guard (Release)
docs/design.md                    Design decisions log, with measurements
docs/performance-plan.md          Performance plan: sequence, methodology, acceptance criteria
docs/itch-replay.md               ITCH format, data download, options, sample output, error handling
docs/benchmarks.md                How the benchmarks work and what they time
docs/testing.md                   What each test covers and what it does not prove
```
