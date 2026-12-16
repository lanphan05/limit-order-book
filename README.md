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
| Baseline book: `std::map` levels, FIFO `std::list` per level, id → iterator index | ✅ |
| `add_limit`, `add_market`, `cancel`, `best_bid/ask`, `volume_at` | ✅ |
| 12 passing unit tests | ✅ |
| `modify` | 🟡 **your exercise**: 4 tests waiting (see below) |
| Synthetic benchmark (`ob_benchmark`): throughput + p50/p99 latency | ✅ |
| ITCH 5.0 streaming decoder + message counter (`ob_itch_stats`), stage 1 | ✅ |
| Rebuild one symbol's book from ITCH (`ob_itch_replay`), stage 2 | ✅ |
| ITCH-replay benchmarks, optimizations | ⬜ weeks 2–4 |

## Build and run

Requires CMake ≥ 3.20, a C++20 compiler (GCC 11+, Clang 14+, or Apple Clang 15+) and zlib
(preinstalled on macOS and on GitHub's Ubuntu runners; `apt install zlib1g-dev` elsewhere).
GoogleTest is downloaded automatically on first configure.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure   # run tests
./build/ob_demo                               # walkthrough

# Debug build with AddressSanitizer + UBSan
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DOB_SANITIZE=ON
cmake --build build-asan -j && ctest --test-dir build-asan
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

## Market data: NASDAQ TotalView-ITCH 5.0 sample

Week 2 replays a real ITCH 5.0 file. The file is **not in Git** (`data/` is in `.gitignore`);
download it yourself with the commands below.

**What the file is.** TotalView-ITCH is Nasdaq's full-depth, order-by-order market data feed.
Each file is one whole trading day of binary ITCH 5.0 messages (system events, stock directory,
add / execute / cancel / delete / replace orders, trades, and so on) for every Nasdaq-listed
security. Messages are big-endian, and in this file each one is preceded by a 2-byte length.
It is **historical** data, not current market data.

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

### Counting the messages (`ob_itch_stats`)

Stage 1 of the ITCH work: a streaming decoder. It reads the `.gz` through zlib a block at a time
(1 MiB frame buffer), so the 7.7 GiB day never sits in memory, and it does not build a book yet.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j --target ob_itch_stats
./build/ob_itch_stats data/12302019.NASDAQ_ITCH50.gz --ticker AAPL   # --limit N stops after N messages
```

It prints the count of every message type (decoded / truncated / malformed), unsupported type
bytes, stream problems (cut-off frame, gzip error, end-of-session marker), the Stock Directory
size and, for `--ticker`, the stock locate, per-type counts, execution totals (printable and
non-printable `C` kept apart) and an order-reference check. Exit code 0 means the file decoded
cleanly, 2 means it found problems. Results for the sample file are in
[docs/design.md](docs/design.md).

### Rebuilding a book (`ob_itch_replay`)

Stage 2: applies one ticker's order messages to an `OrderBook`, in feed order, without ever
matching (ITCH reports executions that already happened).

| ITCH | Meaning | `OrderBook` call |
| --- | --- | --- |
| `R` | Stock Directory | symbol -> stock locate; selects the ticker |
| `A` / `F` | Add Order (F: with MPID) | `add_resting` (passive insert, back of the level) |
| `E` | Order Executed | `reduce` (keeps queue priority; removed at zero) |
| `C` | Order Executed With Price | `reduce`; the execution price is reported apart from the resting price |
| `X` | Order Cancel | `reduce` (partial cancel) |
| `D` | Order Delete | `cancel` |
| `U` | Order Replace | `replace`: re-key the original to the new ref/price/shares on its side (new time priority) |

```bash
cmake --build build -j --target ob_itch_replay
./build/ob_itch_replay data/12302019.NASDAQ_ITCH50.gz --ticker AAPL --depth 10 --strict \
    --snapshot-times 09:30,12:00,16:00 --output snapshots.csv
./build/ob_itch_replay --help     # every option
```

| Option | What it does |
|---|---|
| `--ticker SYM` / `--all-symbols` | one stock, or every stock in its own book |
| `--depth N` | price levels per side to print and snapshot (default 5) |
| `--snapshot-times LIST` | book at these exchange-local times (`09:30,12:00,16:00` or `"9:30 AM,4:00 PM"`), printed in the summary |
| `--snapshot-every N` | book every N ticker messages (CSV only) |
| `--output FILE` | also write the snapshots as CSV, one row per snapshot |
| `--date YYYY-MM-DD` | trading date for snapshots; by default taken from the file name (`12302019.NASDAQ_ITCH50.gz`) |
| `--strict` | stop at the first malformed frame, replay problem or invariant failure (exit 2) |
| `--verbose` | report every error, not just the first 10 of each kind, plus progress every 10M frames |
| `--check-every N`, `--limit N`, `--stop-at-open` | invariant checks, stop after N frames, give up at 09:30 on an unknown ticker |
| `--summary-csv FILE`, `--top N` | `--all-symbols` only: per-symbol CSV, busiest N symbols |

**Snapshots.** A snapshot for time T is the book **after** every message stamped at or before T
and before any message stamped later (a message at exactly 09:30:00.000000000 is in the 09:30
snapshot). Times are the decoded ITCH timestamps (nanoseconds since midnight, US Eastern); the
machine's clock is never used. ITCH messages carry no date, so the trading date comes from Nasdaq's
`MMDDYYYY` file name or `--date`. Each snapshot has the trading date, the snapshot time, the
stock's last update before it, symbol and locate, best bid and ask, spread, live orders (per
side), levels and total shares per side, and the top `--depth` levels (price, shares, orders).
CSV columns: `trading_date, snapshot_time, snapshot_time_ns, kind, symbol, stock_locate,
last_update_time, last_update_ns, best_bid, best_ask, spread, orders, bid_orders, ask_orders,
bid_levels, ask_levels, total_bid_shares, total_ask_shares`, then `bid_price_i, bid_shares_i,
bid_orders_i` and the same for asks, i = 1..depth (empty where the book has fewer levels).
Prices are dollars with 4 decimals.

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

The `.gz` is streamed through zlib in 1 MiB chunks: the AAPL replay of the 3.5 GB file peaks at
11.5 MB of memory. Malformed frames (frame number, type, length, reason) and replay problems
(time, symbol, message type, order ref, what was wrong) go to stderr as they happen. The summary
on stdout gives per-type counts, shares executed and cancelled, problem counts, invariant
checks, locked/crossed counts per market phase, halts, the snapshots and the final book.

Exit codes: 0 clean; 1 usage, input or output file error; 2 replay errors (malformed frames,
replay problems, invariant failure, crossed during regular hours, a `--strict` stop) or a feed
that ended early (truncated or corrupt `.gz`); 3 the ticker is not in the feed.

**One file, many books.** An ITCH file carries every Nasdaq security's events for the day,
interleaved. Each security has its own book, identified in the feed by a 2-byte *stock locate*
that Nasdaq assigns for that day only and announces in Stock Directory (`R`) messages. List a
day's mapping with:

```bash
./build/ob_itch_directory data/12302019.NASDAQ_ITCH50.gz AAPL NVDA MSFT --csv directory.csv
```

**Choosing the stock.** `--ticker` takes any symbol (case-insensitive, trimmed, 1 to 8
characters). It is resolved to its stock locate from the file's own Stock Directory (`R`)
messages, never from a hard-coded number, and only messages carrying that locate touch the book.
The locate is cached once resolved, so each message is matched by a 16-bit compare. A ticker
is reported missing only after the whole feed has been read (a stock listed intraday gets its
directory entry late): exit code 3, a clear error on stderr and similar symbols.
`--stop-at-open` gives up at the market open instead, which is quicker for a typo.

**Every stock at once.** `--all-symbols` builds an independent book for each stock locate (made
when its `R` message arrives) and prints totals, problems summed over all books, and the
busiest `--top N` symbols; `--summary-csv FILE` writes one row per symbol.
On the 2019-12-30 file at most 1.92 million orders rest at once (15:56), so all 8,906 books
together need roughly 0.3 GB; the replay is single-threaded (see `docs/design.md`, step 4.8,
for memory, scaling and how it could be split across threads).

```bash
./build/ob_itch_replay data/12302019.NASDAQ_ITCH50.gz --ticker msft
./build/ob_itch_replay data/12302019.NASDAQ_ITCH50.gz --all-symbols --summary-csv all.csv --top 20
```

### Download and verify (macOS / Linux)

Needs about 3.3 GiB free for the `.gz`, plus about 7.7 GiB more if you decompress it
(you don't have to: a parser can stream it through `gzip -dc` or zlib).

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

## Layout

```
include/orderbook/types.hpp       Price, Quantity, OrderId, Side, Order, Trade
include/orderbook/order_book.hpp  OrderBook interface + design notes
src/order_book.cpp                Matching engine
apps/demo.cpp                     Small walkthrough executable
include/orderbook/itch.hpp        ITCH 5.0 message structs, big-endian reader, decode()
include/orderbook/itch_stream.hpp Gzip/memory byte sources + BinaryFILE frame reader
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
tests/order_book_test.cpp         GoogleTest suite (incl. disabled modify tests)
tests/itch_test.cpp               Decoder tests on hand-built binary fixtures
tests/itch_replay_test.cpp        Replay tests (message -> book mapping, priority, problems)
tests/symbol_directory_test.cpp   SymbolDirectory tests (conflicts, clear, per-day reset)
tests/stock_filter_test.cpp       End-to-end stock filtering (isolation, directory edge cases)
tests/book_snapshot_test.cpp      Snapshot fields, CSV, trading date, snapshot timing
tests/replay_scenarios_test.cpp   Synthetic ITCH sequences with hand-checked final books
tests/itch_data_test.cpp          Real AAPL day from the Nasdaq file (skips without it)
tests/itch_fixtures.hpp           Shared ITCH binary fixture builders
.github/workflows/ci.yml          Build + test, plain and sanitized
docs/design.md                    Design decisions log (fill in as you go)
```

## Architecture

```
NASDAQ ITCH file -> Streaming Reader -> ITCH Parser -> Symbol Directory / Stock Filter -> Replay Engine -> OrderBook
   (.gz)            itch_stream.hpp     itch.hpp       symbol_directory.hpp               replay_engine.hpp  order_book.hpp
                                                       stock_filter.hpp
```

| Component | Responsibility | Knows ITCH? |
| --- | --- | --- |
| Streaming Reader (`GzipFileSource`, `FrameReader`) | bytes from disk, split into BinaryFILE frames, fixed memory | framing only |
| ITCH Parser (`decode`) | binary message -> typed struct, bounds-checked | yes |
| `SymbolDirectory` | ticker <-> stock locate for one trading day | yes |
| Stock Filter (`SingleStockFilter`, `AllStocksFilter`) | market-wide messages first; route stock messages by locate; hold early ones | yes |
| `ReplayEngine` | translate one stock's ITCH events into OrderBook calls (Adapter) | yes |
| `OrderBook` | bid and ask state, price-time priority, live matching and passive replay calls | **no** |

The CMake targets follow the same lines: `orderbook` depends on nothing, `itch` (reader,
parser, directory) never sees the book, and only `itch_replay` links the two.

## Design (baseline)

- **Prices are integer ticks**, never `double`, so equality and map keys are exact.
- **Bids** live in `std::map<Price, Level, std::greater<>>` (best = highest first),
  **asks** in `std::map<Price, Level, std::less<>>` (best = lowest first).
- **Each level** is a `std::list<Order>`: append at the back, fill from the front (time priority).
- **Index** `unordered_map<OrderId, {side, price, list::iterator}>` makes cancel O(1)
  after the O(log levels) map lookup. `std::list` iterators stay valid when other elements are erased, which is why it's a list and not a vector.
- **Trades print at the resting order's price**; the aggressor gets any price improvement.

This is intentionally the textbook version. Week 3 replaces it with cache-friendly
structures, and the point of the project is the measured difference.

## Next steps

### Week 1 (Dec 14): finish the core
- [ ] Implement `OrderBook::modify` in `src/order_book.cpp`. Rules to follow:
      quantity decrease at the same price keeps time priority (edit in place);
      a price change or quantity increase loses priority (cancel + re-add, which may trade).
- [ ] Remove the `DISABLED_` prefixes in `tests/order_book_test.cpp` and make all 16 tests pass.
- [ ] Add your own edge-case tests: modify to zero quantity, market order on an empty book, many orders at one level.
- [ ] `git init`, push to GitHub, confirm CI is green.

### Week 2 (Dec 21): real market data
- [x] Download a NASDAQ TotalView-ITCH 5.0 sample (see [Market data](#market-data-nasdaq-totalview-itch-50-sample)).
- [x] Streaming ITCH 5.0 decoder for Add (A/F), Execute (E/C), Cancel (X), Delete (D),
      Replace (U) and Stock Directory (R), plus `ob_itch_stats` (stage 1).
- [x] Rebuild one symbol's book (`ob_itch_replay`, stage 2); locked/crossed book counted by
      market phase (AAPL: never locked or crossed on 30 Dec 2019).
- [ ] Random order generator to fuzz matching separately from the feed.
- [ ] `bench/` with Google Benchmark; record baseline throughput and latency.

### Week 3 (Dec 28): make it fast
- [ ] Profile (`perf record` / callgrind) and list the hot spots.
- [ ] Price-indexed array of levels + intrusive linked lists instead of `std::map`/`std::list`.
- [ ] Pre-allocated object pool: zero heap allocation while matching.
- [ ] Lock-free SPSC ring buffer between parser thread and matching thread.
- [ ] Record before/after numbers for every change in `docs/design.md`.

### Week 4 (Jan 4): ship it
- [ ] p50 / p99 / p99.9 latency histogram and charts.
- [ ] ThreadSanitizer run on the threaded pipeline.
- [ ] Final README: architecture diagram, design decisions, benchmark table, limitations.
- [ ] Add to CV; start applying to trading firms and e-trading teams.
- [ ] Optional: TCP order gateway or a basic FIX parser.

## Interview talking points to prepare
- Why `std::map` first, and what it costs (pointer chasing, allocation per node).
- Why cancel needs the id → iterator index.
- What changed when you moved to arrays + object pools, with numbers.
- How you validated correctness against the ITCH feed.
