# Low-latency limit order book (C++20)

Project 1 of my finance SWE internship prep. A single-symbol limit order book with
price-time priority, fed by real NASDAQ ITCH 5.0 data, then profiled and optimized,
with measured before/after latency numbers.

**Who it's for:** trading firms and bank e-trading teams. The order book is the
core data structure of every exchange and market maker, and it's the go-to
system-design question in those interviews.

## Goals

1. **Correct:** price-time priority, partial fills, multi-level sweeps, cancels, modifies.
2. **Real data:** rebuild a symbol's book from a NASDAQ TotalView-ITCH 5.0 file.
3. **Fast, and proven fast:** benchmark harness, profile, optimize, and publish
   p50 / p99 / p99.9 latency for every change.
4. **Production habits:** unit tests, sanitizers, CI, clear design write-up.

## What works today

| Piece | Status |
| --- | --- |
| CMake + GoogleTest + clang-format + GitHub Actions CI (with ASan/UBSan) | ✅ |
| `Order`, `Trade`, integer-tick prices | ✅ |
| Book: sorted level arrays, pooled intrusive FIFO per level, flat hash index (Stage 3; was `std::map` + `std::list` + `unordered_map`) | ✅ |
| `add_limit`, `add_market`, `cancel`, `best_bid/ask`, `volume_at` | ✅ |
| 200 passing tests (unit, synthetic ITCH scenarios), allocation guards, an opt-in real-data AAPL test | ✅ |
| `modify` | 🟡 **your exercise**: 4 tests waiting (see below) |
| Synthetic benchmark (`ob_benchmark`): throughput + p50/p99 latency | ✅ |
| ITCH 5.0 streaming decoder + message counter (`ob_itch_stats`), stage 1 | ✅ |
| Rebuild one symbol's book from ITCH (`ob_itch_replay`), stage 2 | ✅ |
| ITCH-replay benchmarks and optimizations, CI performance guard (Stage 3) | ✅ see [Performance](#performance-stage-3) |

## Build and run

Requires CMake ≥ 3.20, a C++20 compiler (GCC 11+, Clang 14+, or Apple Clang 15+) and zlib
(preinstalled on macOS and on GitHub's Ubuntu runners; `apt install zlib1g-dev` elsewhere).
GoogleTest is downloaded automatically on first configure.

Optional, recommended for ITCH replay: **zlib-ng** (`brew install zlib-ng`, or build it from
source), which inflates the day's `.gz` file about 27% faster. CMake uses it automatically when
it finds it (`-DOB_INFLATE=auto`, the default); `-DOB_INFLATE=zlib` or `-DOB_INFLATE=zlib-ng`
forces one. The configure output and `--timing` both say which one a build uses.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure   # run tests
./build/ob_demo                               # walkthrough

# Debug build with AddressSanitizer + UBSan
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DOB_SANITIZE=ON
cmake --build build-asan -j && ctest --test-dir build-asan

# ThreadSanitizer (the --reader-thread input thread)
cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=Debug -DOB_TSAN=ON
cmake --build build-tsan -j && ctest --test-dir build-tsan
```

Tests: unit tests, synthetic ITCH integration scenarios with known final books, and an opt-in
test that replays a whole AAPL day from the real Nasdaq file (it skips when the file is absent).
What each covers, how to run the real-data test, and what it does and does not prove are in
[docs/testing.md](docs/testing.md).

## Benchmark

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
[docs/design.md](docs/design.md). This is **not** an ITCH replay.

## Performance (Stage 3)

Stage 3 made the ITCH replay faster without changing what it computes. The snapshot CSV, the
AAPL summary and the all-symbols summary CSV are byte-identical to Stage 2's (timing lines
aside). The plan is in [docs/performance-plan.md](docs/performance-plan.md), and every step,
with its commands and raw numbers, is in [docs/design.md](docs/design.md).

### Before and after

All numbers were measured on the development machine: an Ubuntu 22.04 arm64 VM with 4 vCPUs
and 3.9 GB of RAM, GCC 11.4, Release builds. The VM is noisy, so only runs made back to back
are compared. Where a cell gives a range, it is the spread of repeated runs.

| Workload (30 Dec 2019 Nasdaq file) | Stage 2 | Stage 3 | Change |
| --- | --- | --- | --- |
| AAPL, full day from the `.gz` | 51.6 s (zlib) | 25.8 to 28.1 s (zlib-ng, `--reader-thread`) | about 2x faster |
| AAPL, full day from the raw `.itch` file | not measured | 6.5 to 6.7 s (`--reader-thread`) | |
| AAPL, first 48M messages, raw file | 10.83 s | 1.27 s | 8.5x faster |
| All symbols, first 48M messages, raw file | 38.42 s, 299 MB | 12.26 s, 277 MB | 3.1x faster |
| All symbols, 20M messages in memory (`ob_replay_bench`) | 8.79 s | 4.82 s | 1.8x faster |
| AAPL, 20M messages in memory, `--validate-all` vs default | 0.726 s | 0.228 s | 3.2x faster |
| `ob_benchmark` (live matching), throughput | 10.86 M ops/s | 17.25 M ops/s | 1.6x |
| `ob_benchmark`, p99 latency | 291 ns | 209 ns | |

The last two rows use the synthetic matching workload, not ITCH. The `--validate-all` row
compares the default with the Stage 2 behaviour on today's code (Stage 2 decoded every
message). Latency percentiles by ITCH message type are in `docs/design.md` (step 4).

What made the difference:

- **Input.** zlib-ng inflates about 27% faster than zlib. `--reader-thread` overlaps gunzip
  with the replay. A raw `.itch` file skips gunzip entirely.
- **Header-first filtering.** With one ticker, about 99% of the messages belong to other
  stocks. They are now skipped after reading 11 header bytes, without a full decode.
- **The book.** It now uses pooled order nodes in intrusive FIFO lists, a flat open-addressing
  index, and sorted level arrays with the best price at the back. Before, it used `std::list`,
  `std::unordered_map` and `std::map`.
- **No per-message allocation.** Once the books reach their working size, the replay makes no
  heap allocations. `ob_replay_bench` proves it on every run (see below).

### Options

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
everything still works with plain zlib. See [Build and run](#build-and-run).

### `ob_replay_bench`: in-memory replay benchmark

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

### CI performance guard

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

## Historical Market Data Replay

The order book is rebuilt, one message at a time, from a real day of Nasdaq data: every order
that was added, executed, cancelled, deleted or replaced in AAPL (or any other Nasdaq stock) on
30 December 2019.

### Motivation

A matching engine tested only on synthetic orders can be correct and still be untested against
what real books do: tens of thousands of resting orders, a few hot price levels, millions of
cancels, intraday halts and an opening and closing cross. Replaying Nasdaq's own order-by-order
feed gives the book a realistic workload and a strong correctness check. Every execution, cancel
and delete in the feed names an order that must already be resting with enough shares, so a
mistake in the book shows up as a reference error almost immediately. It is also the workload
the week 3 latency work will be measured on.

### Financial terms

| Term | Meaning |
| --- | --- |
| Limit order book | All resting buy (bid) and sell (ask) orders for one stock, grouped by price |
| Bid / ask, best bid / best ask | Prices buyers / sellers are willing to trade at; the highest bid and lowest ask form the top of book |
| Spread | Best ask minus best bid |
| Price level | All orders at one price on one side; within it, orders queue first in, first out |
| Price-time priority | Better price first; at the same price, earlier order first |
| Execution | A trade against a resting order; reduces it, and removes it at zero shares |
| Cancel / delete | Remove some (cancel, `X`) or all (delete, `D`) of a resting order's shares |
| Replace | Cancel-and-replace with a new reference, price and size; the order loses its queue position |
| Locked / crossed book | Best bid equal to / above best ask; normal only around auctions or outside regular hours |
| Halt / pause | Trading in one stock stopped by the exchange or a volatility pause; orders may rest but not execute |
| Regular hours | 09:30 to 16:00 US Eastern, marked in the feed by System Event `Q` and `M` |
| Ticker / stock locate | The symbol (`AAPL`) / Nasdaq's 2-byte number for it, assigned per trading day |

### Nasdaq TotalView-ITCH 5.0

TotalView-ITCH is Nasdaq's full-depth, order-by-order market data feed. Every order event for
every Nasdaq-listed security goes out as a fixed-layout, big-endian binary message, in time
order, with a nanosecond timestamp (since midnight, US Eastern). Nasdaq publishes sample days as
gzip files in which each message is preceded by a 2-byte length (BinaryFILE framing). A file is
one whole trading day for all stocks, interleaved: about 269 million messages, 3.3 GiB
compressed and 7.7 GiB uncompressed for the sample day used here. The data is historical, not
live.

| | |
| --- | --- |
| Source listing | <https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/> (official Nasdaq sample directory) |
| File | `12302019.NASDAQ_ITCH50.gz` |
| Format | Nasdaq TotalView-ITCH **5.0** (`ITCH50` in the name), gzip-compressed |
| Trading date | **Monday, 30 December 2019** (from the `MMDDYYYY` filename prefix; uploaded 31 Dec 2019) |
| Compressed size | 3,524,013,057 bytes (~3.3 GiB), as listed and as the server's `Content-Length` |
| Uncompressed size | 8,251,407,909 bytes (~7.7 GiB), measured with `gzip -dc | wc -c` |
| Checksum | The listing shows `12302019.NASDAQ_ITCH50.gz.md5sum`, but the server returns **404** for it (checked 14 Dec 2026), so no MD5 could be verified. |

Why this file: it is the smallest file in the directory whose name explicitly says
`NASDAQ_ITCH50`. Other entries are different products or formats (`tvagg.gz`, the `NOII/`
folder, `S010303-v2.zip`) or are much larger (`S…-v50.txt.gz`, `itch50_…gz`, 4–18 GB).

Verified on 14 Dec 2026: byte size matches the listing, `gzip -t` passes, and the first
decompressed messages are a 12-byte System Event `S` with code `O` (start of messages) at
03:04:32 a.m., then 39-byte Stock Directory `R` records, which is the ITCH 5.0 layout.
Local MD5 for reference (not checked against Nasdaq): `23514ef98821448a3f8f4c5b4095f3f5`.

### Supported message types

All 23 message types in the ITCH 5.0 spec are recognised and length-checked. The ones below are
decoded field by field; the rest keep their header (type, locate, timestamp) only. The book
is built from:

| ITCH | Meaning | Effect |
| --- | --- | --- |
| `S` | System Event | market phase (`O` start of messages, `S` start of system hours, `Q` market open, `M` market close, `E`, `C`) |
| `R` | Stock Directory | registers symbol <-> stock locate for the day; resolves the selected ticker |
| `H` | Stock Trading Action | the stock's trading state (`T` trading, `H` halted, `P` paused, `Q` quotation only) |
| `A` / `F` | Add Order (`F`: with MPID) | `add_resting`: passive insert at the back of its price level |
| `E` | Order Executed | `reduce` at the resting price; keeps queue position; removed at zero |
| `C` | Order Executed With Price | `reduce`; the execution price is reported apart from the resting price |
| `X` | Order Cancel | `reduce` (partial cancel) |
| `D` | Order Delete | `cancel` (the whole remaining order) |
| `U` | Order Replace | `replace`: new ref, price and size on the original's side; back of the queue |

Other messages (trades `P`/`Q`/`B`, NOII `I`, RPII, LULD, MWCB, IPO, ...) are counted per
stock, but they do not change the book. They describe trades or auctions, not
resting orders.

### Historical replay versus live matching

| | Live matching (`add_limit`, `add_market`, `modify`) | Historical replay (`add_resting`, `reduce`, `cancel`, `replace`) |
| --- | --- | --- |
| Who decides trades | this book: an incoming order matches resting ones | the exchange already did; the feed reports the result |
| Crossing order | trades immediately | rests as given (never matched); a crossed book is counted, not fixed |
| Execution | generated by `match()` | applied by reference (`E`/`C` name the resting order) |
| Errors | invalid input rejected | returned as an explicit `ReplayResult` (`UnknownId`, `QuantityTooLarge`, ...) and counted |

Both sets of calls work on the same `OrderBook`, but replay never calls `match()`. Replay must
reproduce what happened, not decide what should have happened.

### Stock symbol and stock locate filtering

A file interleaves every stock, and each message names its stock only by a 2-byte **stock
locate**. Nasdaq assigns locates alphabetically each day and announces them in Stock Directory
(`R`) messages before the open. On 2019-12-30, AAPL is 13, MSFT 5291, NVDA 5708 and SPY 7451;
another day can differ, so no locate is hard-coded.

- `--ticker` takes any symbol: case-insensitive, trimmed, 1 to 8 printable characters.
  Directory symbols are space-padded to 8 bytes on the wire and normalised before comparison.
- The ticker is resolved when its `R` message arrives. The locate is then cached, so each
  message is routed by one 16-bit compare, not a string lookup.
- Market-wide messages (locate 0, and every `R`) are always processed. Messages for other
  stocks are skipped. Messages for a locate with no directory entry yet are held, in order,
  and applied if the entry arrives later.
- A ticker is reported missing only after the whole feed is read, because a stock listed
  intraday gets its entry late. That case exits 3 with similar symbols. `--stop-at-open`
  gives up at 09:30 instead.
- `--all-symbols` keeps one independent book per locate, in a vector indexed by locate (65,536
  slots, no hashing).

```bash
./build/ob_itch_directory data/12302019.NASDAQ_ITCH50.gz AAPL NVDA MSFT   # symbol -> locate
```

### System architecture

```
                         +-----------------------------+
 12302019.NASDAQ_ITCH50  |  Streaming Reader           |  GzipFileSource (zlib, 1 MiB chunks)
 .gz  (3.3 GiB) -------> |  itch_stream.hpp            |  FrameReader: 2-byte length framing
                         +--------------+--------------+
                                        | one frame (bytes)
                         +--------------v--------------+
                         |  ITCH Parser   itch.hpp     |  decode(): bytes -> typed struct,
                         |                             |  bounds-checked, never throws
                         +--------------+--------------+
                                        | Message (std::variant)
                         +--------------v--------------+     +------------------------------+
                         |  Stock Filter               |<--->|  SymbolDirectory             |
                         |  stock_filter.hpp           |     |  ticker <-> locate, per day  |
                         |  market-wide first, route   |     +------------------------------+
                         |  by locate, hold early ones |
                         +--------------+--------------+
                                        | this stock's messages
                         +--------------v--------------+
                         |  Replay Engine (Adapter)    |  A/F/E/C/X/D/U -> OrderBook calls,
                         |  replay_engine.hpp          |  stats, problems, trading state
                         +--------------+--------------+
                                        |
                         +--------------v--------------+
                         |  OrderBook  order_book.hpp  |  protocol-neutral: no ITCH inside
                         +-----------------------------+

  replay() in itch_replay.hpp drives the pipeline; book_snapshot.hpp captures and exports books.
```

| Component | Responsibility | Knows ITCH? |
| --- | --- | --- |
| Streaming Reader (`GzipFileSource`, `RawFileSource`, `FrameReader`) | bytes from disk, split into frames, fixed memory | framing only |
| ITCH Parser (`decode`) | binary message -> typed struct | yes |
| `SymbolDirectory` | ticker <-> stock locate for one trading day; conflicts reported | yes |
| Stock Filter (`SingleStockFilter`, `AllStocksFilter`) | route by locate; market phase; pending buffer | yes |
| `ReplayEngine` | translate one stock's events into `OrderBook` calls; count everything | yes |
| `OrderBook` | bids and asks, price-time priority; live matching and passive replay calls | **no** |

The CMake targets follow the same boundaries. `orderbook` depends on nothing, `itch` (reader,
parser, directory) never sees the book, and only `itch_replay` links the two. The one
interface (`StockFilter`) exists because `replay()` drives two real implementations. The
engine is a concrete Adapter, because there is only one protocol.

### Build and replay

Requires CMake 3.20+, a C++20 compiler and zlib (see [Build and run](#build-and-run)). Get the
data file first (next section), then:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j --target ob_itch_replay
./build/ob_itch_replay data/12302019.NASDAQ_ITCH50.gz --ticker AAPL --depth 10 \
    --snapshot-times "09:30 AM,12:00 PM,04:00 PM" --output snapshots.csv
./build/ob_itch_replay --help                                         # every option
./build/ob_itch_replay data/12302019.NASDAQ_ITCH50.gz --all-symbols --summary-csv all.csv
./build/ob_itch_stats  data/12302019.NASDAQ_ITCH50.gz --ticker AAPL  # decode-only counts
```

| Option | What it does |
|---|---|
| `--ticker SYM` / `--all-symbols` | one stock, or every stock in its own book |
| `--depth N` | price levels per side to print and snapshot (default 5) |
| `--snapshot-times LIST` | snapshots at exchange-local times (`09:30,12:00,16:00` or `"9:30 AM,4:00 PM"`) |
| `--snapshot-every N` | a snapshot every N ticker messages (CSV only) |
| `--output FILE` | also write snapshots as CSV, one row per snapshot |
| `--date YYYY-MM-DD` | trading date for snapshots (default: from the `MMDDYYYY` file name) |
| `--strict` | stop at the first malformed frame, replay problem or invariant failure |
| `--verbose` | report every error, not just the first 10 of each kind; progress every 10M frames |
| `--check-every N` | full book invariant check every N applied messages (always once at the end) |
| `--limit N`, `--stop-at-open` | stop after N frames; give up at 09:30 on an unknown ticker |
| `--summary-csv FILE`, `--top N` | `--all-symbols` only: per-symbol CSV, busiest N symbols |

#### Download and verify the data

```bash
mkdir -p data && cd data
# -C - resumes a partial download; --retry survives a dropped connection
curl -fL --retry 5 -C - -o 12302019.NASDAQ_ITCH50.gz \
  "https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/12302019.NASDAQ_ITCH50.gz"

# 1. size must match the listing exactly
stat -f %z 12302019.NASDAQ_ITCH50.gz      # macOS; Linux: stat -c %s ...  -> 3524013057

# 2. gzip integrity check (reads the whole file, checks the CRC32; silent on success)
gzip -t 12302019.NASDAQ_ITCH50.gz && echo OK

# 3. uncompressed size (gzip -l is wrong for files over 4 GiB, so count the bytes)
gzip -dc 12302019.NASDAQ_ITCH50.gz | wc -c

# 4. MD5, only if Nasdaq starts serving the .md5sum file again
curl -fsSL "https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/12302019.NASDAQ_ITCH50.gz.md5sum"
md5 12302019.NASDAQ_ITCH50.gz             # Linux: md5sum
```

The expected size is 3,524,013,057 bytes and `gzip -t` must pass. The file is never committed
(`data/`, `*.gz` and `*.itch` are in `.gitignore`).

### Example output and actual AAPL results

`./build/ob_itch_replay data/12302019.NASDAQ_ITCH50.gz --ticker AAPL`. This is real output,
abridged, from one run on one core of a Linux VM. Your timings will differ.

```
Replay statistics
  selected ticker                               AAPL
  trading date                            2019-12-30
  resolved stock locate                           13  (from the feed's Stock Directory)

Messages (each indented line is a part of the line above it)
  frames read                            268,744,780
    decode errors                                  0  (malformed frames, skipped)
    decoded messages                     268,744,780
      market-wide                              8,916  (Stock Directory, and locate 0: System Event, ...)
      other stocks, skipped              267,216,000  (unrelated stock messages)
      held, stock never resolved                   0
      AAPL messages                        1,519,864  (stock-specific: routed to the book)
        order book modifications           1,512,179  (A/F/E/C/X/D/U that changed the book)
        no book change                         7,685  (H, trades, NOII, ..., and rejected messages)
  check: parts add up to decoded messages: yes

Order book operations (AAPL messages received -> applied to the book)
  adds (A/F)                     698,744 -> 698,744
  executions (E/C)                60,543 -> 60,543
  cancellations (X)                1,467 -> 1,467
  deletions (D)                  654,457 -> 654,457
  replacements (U)                96,968 -> 96,968

Live orders
  peak                                        27,110  at 15:59:58.236007857
  final                                            0  at 20:05:00.000040070

Market state
  system events          O@03:04:32 S@04:00:00 Q@09:30:00 M@16:00:00 E@20:00:00 C@20:05:00

Integrity (each should be 0)
  unknown order references                         0
  invariant violations                             0

Locked / crossed book (messages after which bid == ask / bid > ask)
  pre-market     locked          0   crossed          0
  regular hours  locked          0   crossed          0
  post-market    locked          0   crossed          0

Performance (measured with std::chrono::steady_clock around the whole replay: ...)
  replay duration                             70.729 s
  decoded messages processed               3,799,651 /s
```

What the AAPL day shows:

- Every one of the 1.51 million AAPL order events applied cleanly.
- The book was never locked or crossed, in any session.
- Its size peaked at 27,110 resting orders just before the close.
- It was empty after Nasdaq's end-of-day purge.
- The whole run used 11.5 MB of memory at peak (measured with `/usr/bin/time -v`).

Other measured runs on the same machine:

- **NVDA and MSFT:** both replayed with 0 problems.
- **All symbols, first 100M frames (to 11:07):** 1.76 M orders resting across 8,891 books,
  304 MB peak memory, 95 s.
- **Market-wide peak:** 1,924,078 live orders at 15:56, measured by a separate scan of the
  whole file.

### Order book snapshots

A snapshot at time T is the book **after** every message stamped at or before T, and before
any message stamped later, so a message at exactly 09:30:00.000000000 is included. Times are
the decoded ITCH timestamps; the machine's clock is never used. ITCH messages carry no date, so
the trading date comes from the file name or `--date`.

Each snapshot contains:

- the trading date and snapshot time
- the stock's last update before it
- symbol and locate
- best bid, best ask and spread
- live orders, per side
- levels and total shares per side
- the top N levels (price, shares, orders)

`--output` writes one CSV row per snapshot: `trading_date, snapshot_time, snapshot_time_ns,
kind, symbol, stock_locate, last_update_time, last_update_ns, best_bid, best_ask, spread,
orders, bid_orders, ask_orders, bid_levels, ask_levels, total_bid_shares, total_ask_shares`,
then `bid_price_i, bid_shares_i, bid_orders_i` and the same for asks, for i = 1..depth.
Prices are exact 4-decimal dollar strings.

Actual AAPL snapshots, 2019-12-30:

| Time (ET) | Best bid | Best ask | Spread | Live orders | Bid shares | Ask shares |
| --- | --- | --- | --- | --- | --- | --- |
| 09:30 | 289.53 | 289.74 | 0.21 | 835 | 20,266 | 63,201 |
| 12:00 | 290.45 | 290.49 | 0.04 | 21,657 | 1,487,047 | 528,273 |
| 16:00 | 291.63 | 291.73 | 0.10 | 27,106 | 2,177,901 | 1,126,043 |

```
  2019-12-30 12:00:00.000000000 ET  AAPL (locate 13)
    last AAPL update  11:59:59.919223998
    best bid 290.4500     best ask 290.4900     spread 0.0400
    live orders 21,657 (bids 16,726, asks 4,931)
    total shares: bid 1,487,047 on 3749 levels, ask 528,273 on 971 levels
    bid shares  orders          bid | ask          orders  ask shares
           200       2     290.4500 | 290.4900     1       100
           100       1     290.4400 | 290.5000     3       700
```

### Error handling

| Problem | Handling |
| --- | --- |
| Usage error, missing input, unwritable output | message on stderr, exit 1, before any replay |
| Truncated or corrupt `.gz`, cut-off frame | replay ends, message on stderr, exit 2 (never mistaken for a missing ticker) |
| Malformed or unknown message | skipped and counted; reported on stderr with frame number, type, length and reason |
| Book problem (unknown ref, over-execution, duplicate add, zero price, ...) | `OrderBook` returns an explicit `ReplayResult`, the book is unchanged, and the problem is counted and reported with time, symbol, type and ref |
| Invariant failure | counted, first error kept |
| Crossed book in regular hours | counted per market phase |
| Ticker not in the feed | exit 3 after the whole feed, with similar symbols |
| `--strict` | the first of any of the above stops the replay, exit 2 |

Without `--strict`, problems are counted and the replay carries on, so one pass audits a whole
day. Nothing in the replay path throws. Exit codes: 0 clean, 1 usage or file error, 2 replay
errors or a feed that ended early, 3 ticker not found.

### Testing

```bash
ctest --test-dir build --output-on-failure        # 200 unit + synthetic tests and the allocation guards, no data needed
ITCH_DATA_FILE=data/12302019.NASDAQ_ITCH50.gz ./build/itch_data_tests   # whole AAPL day
```

The suite has three layers:

- **Unit tests** for every book operation and replay rule.
- **Synthetic ITCH integration tests.** Fixed message sequences with hand-checked final books
  run through the whole pipeline.
- **A real-data test** that replays the full AAPL day and checks symbol resolution, clean
  decoding, book invariants, zero reference errors, sensible snapshots, reproducibility and
  the recorded statistics. It passes 7 of 7 in 80 s. Without the file it reports SKIPPED, and
  with `-DOB_DATA_TESTS=ON` it runs under `ctest -L data`.

[docs/testing.md](docs/testing.md) maps each case to its tests. It also explains why internal
consistency is not proof of historical accuracy without an external reference.

### Time and space complexity

n = resting orders, L = price levels on one side, k = orders at one level, d = snapshot depth.

| Operation | Time | Notes |
| --- | --- | --- |
| Decode one message | O(1) | fixed layouts; bounds-checked |
| Route one message | O(1) | 16-bit locate compare (single) or array index (all symbols) |
| Directory register / lookup | O(1) average | two hash maps; symbols fit in small-string storage |
| `add_resting` | O(1) near the best price, else O(log L) + shift | level found by scanning back from the best, then binary search; hash index insert |
| `reduce` (partial) | O(1) avg | hash lookup; keeps queue position |
| `reduce` to zero, `cancel` | O(1) avg + O(log L) | empty level erased |
| `replace` | O(1) avg + O(log L) | same pool node relinked and re-keyed: no allocation |
| Best bid / ask | O(1) | back of the level array |
| Snapshot | O(n) | side totals walk the side; top levels O(d + orders in them) |
| Invariant check | O(n) | optional, every N messages |

The whole day is O(messages) time. Memory is O(n + L + symbols) and does not depend on file
size. The reader holds a fixed 1 MiB buffer. A resting order costs a 48 B pool node plus 32
to 64 B of hash index (both grow by doubling); before Stage 3 it was about 115 B of heap.

### Known limitations

- **Mostly single-threaded.** Only `--reader-thread` uses a second thread, for input. From
  the `.gz`, a one-stock replay is bound by gunzip; from a raw file, by disk reads. The all-symbols replay runs on one thread (a parallel
  mode is planned but not built).
- **One trading day per run.** Locates are only valid within a day, so `replay()` resets the
  filter.
- **No external validation.** Results are internally consistent and reproducible, but they
  are not compared with an independent record of Nasdaq's book. See
  [docs/testing.md](docs/testing.md).
- **Auctions are not modelled.** The opening and closing crosses arrive as trade messages and
  do not change the book; the book's own orders are executed via `E`/`C` as reported.
- **Snapshots are in-process only.** There is no streaming output beyond the CSV.
- **`--all-symbols` exits 2 on this file**, because a few books (6 in the first 30M messages)
  cross briefly during regular hours.
- **Memory has no limit flag.** The pending buffer is capped (1M messages), but book memory
  grows with live orders. For all symbols at the day's peak it is projected at about 0.33 GB
  (304 MB was measured at 1.76M live orders).

### Future performance optimisations

To be done after correctness, and measured before and after, as in week 3:

- ~~**Faster decompression.**~~ Done in Stage 3: zlib-ng (`OB_INFLATE`) and a reader thread
  (`--reader-thread`), and raw `.itch` input (decompress once).
- ~~**Flat level arrays** instead of `std::map`.~~ Done in Stage 3, step 3c: a sorted array
  per side, best price at the back (a price-indexed array does not fit ITCH's price range).
- ~~**Intrusive order lists in a pool allocator** instead of `std::list` plus
  `std::unordered_map` nodes.~~ Done in Stage 3, step 3a/3b (see `docs/design.md`).
- **Cached per-level and per-side totals**, making snapshots O(d).
- ~~**Decode only what is needed.**~~ Done in Stage 3, step 2: header-first filtering
  (`--validate-all` turns it off).
- **Parallel all-symbols replay.** Shard by locate across worker threads, each owning its books,
  with one reader thread. This only helps after decompression stops being the bottleneck; see
  `docs/design.md`, step 4.8.

### Decode-only counter (`ob_itch_stats`)

`ob_itch_stats` decodes the file without building a book. It prints counts per message type,
stream problems, the directory size and, for `--ticker`, per-type counts and an
order-reference check. It is useful for validating a new file before replaying it.

## Layout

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
tests/order_book_test.cpp         GoogleTest suite (incl. disabled modify tests)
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
docs/design.md                    Design decisions log (fill in as you go)
docs/performance-plan.md          Stage 3 plan: sequence, methodology, acceptance criteria
```

## Design (baseline)

- **Prices are integer ticks**, never `double`, so equality and map keys are exact.
- **Each side** is a sorted `std::vector` of {price, level} with the best price at the back
  (bids ascending, asks descending); levels themselves sit in a pool. Most changes happen at the
  top of the book, so finding a level usually means looking at the last few entries.
  (Weeks 1 and 2 used `std::map`.)
- **Each level** is an intrusive FIFO through a pool of order nodes (prev/next indices):
  append at the back, fill from the front (time priority). Freed nodes are reused, so a busy
  book stops allocating once it has grown. (Weeks 1 and 2 used `std::list<Order>`.)
- **Index**: a flat open-addressing hash table, order id -> pool node, makes cancel O(1).
  (Weeks 1 and 2 used `unordered_map<OrderId, {side, price, list::iterator}>`.)
- **Trades print at the resting order's price**; the aggressor gets any price improvement.

Weeks 1 and 2 used the textbook version on purpose; Stage 3 replaced the list and index with
the pool and flat table above, and `docs/design.md` records the measured difference.

## Next steps

### Week 1 (Dec 14): finish the core
- [ ] Implement `OrderBook::modify` in `src/order_book.cpp`. Rules to follow:
      quantity decrease at the same price keeps time priority (edit in place);
      a price change or quantity increase loses priority (cancel + re-add, which may trade).
- [ ] Remove the `DISABLED_` prefixes in `tests/order_book_test.cpp` and make all 16 tests pass.
- [ ] Add your own edge-case tests: modify to zero quantity, market order on an empty book, many orders at one level.
- [ ] `git init`, push to GitHub, confirm CI is green.

### Week 2 (Dec 21): real market data
- [x] Download a NASDAQ TotalView-ITCH 5.0 sample (see [Historical Market Data Replay](#historical-market-data-replay)).
- [x] Streaming ITCH 5.0 decoder for Add (A/F), Execute (E/C), Cancel (X), Delete (D),
      Replace (U) and Stock Directory (R), plus `ob_itch_stats` (stage 1).
- [x] Rebuild one symbol's book (`ob_itch_replay`, stage 2); locked/crossed book counted by
      market phase (AAPL: never locked or crossed on 30 Dec 2019).
- [ ] Random order generator to fuzz matching separately from the feed.
- [ ] `bench/` with Google Benchmark; record baseline throughput and latency.

### Week 3 (Dec 28): make it fast
- [ ] Profile (`perf record` / callgrind) and list the hot spots.
- [x] Level arrays + intrusive linked lists instead of `std::map`/`std::list` (sorted arrays;
      a price-indexed array does not fit ITCH's price range).
- [x] Object pool: zero heap allocation per message once the books have grown.
- [ ] Lock-free SPSC ring buffer between parser thread and matching thread.
- [x] Record before/after numbers for every change in `docs/design.md`.

### Week 4 (Jan 4): ship it
- [x] p50 / p99 / p99.9 latency histogram, by message type (charts still to do).
- [x] ThreadSanitizer run on the threaded pipeline (in CI).
- [ ] Final README: architecture diagram, design decisions, benchmark table, limitations.
- [ ] Add to CV; start applying to trading firms and e-trading teams.
- [ ] Optional: TCP order gateway or a basic FIX parser.

## Interview talking points to prepare
- Why `std::map` first, and what it costs (pointer chasing, allocation per node).
- Why cancel needs the id → iterator index.
- What changed when you moved to arrays + object pools, with numbers.
- How you validated correctness against the ITCH feed.
