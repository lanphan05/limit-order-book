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
| ITCH parser, ITCH-replay benchmarks, optimizations | ⬜ weeks 2–4 |

## Build and run

Requires CMake ≥ 3.20 and a C++20 compiler (GCC 11+, Clang 14+, or Apple Clang 15+).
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

## Layout

```
include/orderbook/types.hpp       Price, Quantity, OrderId, Side, Order, Trade
include/orderbook/order_book.hpp  OrderBook interface + design notes
src/order_book.cpp                Matching engine
apps/demo.cpp                     Small walkthrough executable
apps/benchmark.cpp                Synthetic throughput/latency benchmark (ob_benchmark)
tests/order_book_test.cpp         GoogleTest suite (incl. disabled modify tests)
.github/workflows/ci.yml          Build + test, plain and sanitized
docs/design.md                    Design decisions log (fill in as you go)
```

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
- [ ] Download a NASDAQ TotalView-ITCH 5.0 sample (emi.nasdaq.com/ITCH).
- [ ] `src/itch_parser.cpp`: binary parser for Add (A/F), Execute (E/C), Cancel (X),
      Delete (D), Replace (U). Big-endian, fixed-length messages.
- [ ] Rebuild one symbol's book; assert best bid < best ask throughout.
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
