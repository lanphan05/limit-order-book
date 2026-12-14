# Design decisions log

Write one entry per decision or optimization. Interviewers love this.

## Template

### YYYY-MM-DD: <decision>
- **Context:** what problem or measurement prompted it
- **Options considered:**
- **Choice and why:**
- **Result:** before → after (throughput, p50/p99 latency), how measured

---

### 2026-12-14: Baseline data structures
- **Context:** need a correct reference implementation before optimizing.
- **Choice:** `std::map` per side, `std::list` per level, `unordered_map` id index.
- **Result:** baseline numbers TBD in week 2.

### 2026-12-14: Price validation and `modify` priority rules
- **Context:** `modify` needed explicit rules for validation and time priority, and the book had
  no price validation at all (`add_limit` accepted any `int64` tick).
- **Options considered:** always cancel + re-add (simple, but punishes size reductions); edit
  every modify in place (keeps priority, but lets orders grow or move without queueing again);
  the exchange-style split below.
- **Choice and why:**
  1. **Prices are positive integer ticks.** Integer ticks keep equality and `std::map` keys exact,
     with no floating-point rounding. A price of 0 or less is never a real limit price for the
     instruments this book targets (ITCH equities), so `add_limit` and `modify` both reject
     `price <= 0`. `modify` validates *before* cancelling, so a rejected request cannot delete
     the resting order.
  2. **Same price, smaller quantity keeps time priority.** The order's `std::list` node is edited
     in place through the index iterator, so its FIFO position is untouched. Shrinking only
     gives liquidity back; it never takes queue position from anyone behind it. This matches
     NASDAQ/ITCH behaviour, where a size reduction keeps priority.
  3. **Increasing quantity or changing price loses time priority.** These are a cancel followed
     by `add_limit` with the same id and side, so the order joins the back of its new level and
     may trade immediately if it crosses. Keeping priority here would let a trader reserve an
     early place in the queue with a small order and enlarge it later, or jump straight to the
     front of a different level. The `Side` is copied before `cancel`, because `cancel` erases
     the list node and index entry and the `Locator` iterator dangles afterwards.
  4. **An unchanged order keeps its position.** Same price and same quantity changes nothing, so
     there is nothing to penalise: no state change, no trades, same place in the queue.
- **Known limitation:** `modify` returns only `std::vector<Trade>`. An empty result is returned
  for a successful modify that did not trade *and* for a rejected request (unknown id,
  `price <= 0`, zero quantity), so callers cannot tell them apart. A later API could return a
  status (e.g. `enum class ModifyResult { Modified, UnknownId, Invalid }`) alongside the trades.
- **Tests:** `tests/order_book_test.cpp`, `OrderBook.RejectsNonPositivePrice` and the
  `OrderBookModify.*` suite (FIFO retention, lost priority after increase or price change,
  no-op, invalid inputs, unknown id, immediate trades on reprice).

### 2026-12-14: Synthetic benchmark harness (`apps/benchmark.cpp`)
- **Context:** the roadmap needs measured numbers before any optimization, so later changes can
  be compared against a fixed baseline. ITCH replay comes later; this is a synthetic workload.
- **Options considered:** Google Benchmark micro-benchmarks per call (good for one operation in
  isolation, but a steady-state book needs a realistic mixed stream); timing a live random
  generator (mixes RNG cost into the numbers); a pre-generated deterministic stream replayed
  against the book (chosen).
- **Choice and why:**
  1. **Generate everything first.** `generate()` builds the whole `std::vector<Op>` before any
     clock is read. It drives a private shadow `OrderBook` and a live-id set, removing ids when
     an order is cancelled *or fully filled* (checked against `contains()`), so every cancel and
     modify targets a resting order. The replays must reproduce the generator's counts exactly,
     otherwise the program exits non-zero (`benchmark_smoke` in ctest checks this, also under
     ASan/UBSan in CI).
  2. **Workload.** Prices are integer ticks clamped to 99,000..101,000 (start mid 100,000); new
     quantities 1..100. Intended mix 45% add / 30% cancel / 25% modify. 20% of adds are priced
     0..4 ticks through the opposite best (crossing), the rest 0..49 ticks behind it
     (non-crossing). Modifies are split evenly: quantity decrease (same price, keeps priority),
     quantity increase (+1..50) and price change (±1..10 ticks, may cross). Adds are labelled
     crossing/passive by whether they actually traded. The book stays near 1,000-2,000 resting
     orders, so the run measures a steady state rather than an ever-growing book.
  3. **Deterministic on every compiler.** `std::mt19937_64`'s sequence is fixed by the standard,
     but `std::uniform_int_distribution` is not, so ranges use `rng() % n`. Built with Apple
     Clang 17 (libc++) and GCC 15.2 (libstdc++), seed 20261214 and 200,000 ops gave identical
     counts.
  4. **Timing boundaries.** One untimed warm-up pass over the full stream on a throwaway book.
     Then a *throughput run* on a fresh book: one `steady_clock::now()` before op 1 and one after
     the last op; the interval includes the dispatch loop, reading the pre-built ops, the
     returned `std::vector<Trade>` allocations and summing the trade counts. Then a separate
     *latency run* on a fresh book: `now()` immediately before and after each sampled call
     (`--sample-every K`, default 1 = every op), stored into a `std::vector<uint32_t>` sized and
     zero-filled before the run. Book construction and destruction, printing and sorting for
     percentiles are outside both intervals. Percentiles are nearest-rank.
- **Result (baseline, `std::map` + `std::list`):**

  | | |
  | --- | --- |
  | Command | `./build/ob_benchmark --orders 1000000 --seed 20261214` (`--sample-every 1`) |
  | Build | `cmake -S . -B build -DCMAKE_BUILD_TYPE=Release`; compile flags `-O3 -DNDEBUG -std=c++20 -arch arm64 -Wall -Wextra -Wpedantic -Wshadow -Wconversion` |
  | Compiler | Apple clang 17.0.0 (clang-1700.0.13.3), libc++ |
  | Machine | Apple M3 Pro (11 cores: 5 performance + 6 efficiency), 18 GiB, macOS 26.1, on battery |
  | Operations | 1,000,000: 451,207 adds (361,096 non-crossing, 90,111 crossing), 299,516 successful cancels (0 failed), 249,277 modifies (81,327 qty down, 83,157 qty up, 84,793 price change) |
  | Trades | 148,809 trades, 3,807,082 shares, from 91,234 operations; 1,413 orders resting at the end (peak 1,908) |
  | Throughput | **9.00 M ops/s** (0.1111 s, 111 ns/op mean) |
  | Latency, all ops | **p50 83 ns, p99 292 ns** (p90 167, p99.9 500, max 84,834 ns), 1,000,000 samples, interval 1 |
  | By type (p50 / p99) | passive add 83 / 167; crossing add 167 / 500; cancel 83 / 125; modify qty down 42 / 84; qty up 166 / 292; price change 167 / 292 ns |
  | Repeatability | 4 more runs straight after: 8.85-9.74 M ops/s, p50 83 ns every time, p99 292-333 ns |

  Reading it: quantity-down modifies are fastest because they edit the list node in place; adds
  that cross and modifies that cancel + re-add cost about twice a passive add because they free
  and allocate `std::list` nodes, may create or erase `std::map` levels, and (when they fill)
  walk levels and heap-allocate the returned `std::vector<Trade>`.
- **Measurement limitations:**
  - Synthetic, single-symbol, single-threaded. It is **not** a NASDAQ ITCH replay and says
    nothing about exchange, network or end-to-end latency.
  - On Apple Silicon `steady_clock` ticks at 24 MHz, so every sample is a multiple of about
    41.7 ns (that is why the values are 42, 83, 125, 167...). A back-to-back pair of reads also
    has a median of 41 ns; this overhead is **not** subtracted, so per-op latencies are upper
    bounds with about ±42 ns resolution. The throughput number does not have this problem.
  - The max (tens to hundreds of µs) changes a lot between runs: it is dominated by OS
    preemption and page faults, not the book. p99.9 and max are not stable measures here.
  - Run on a laptop on battery with other work running (load average about 6), with no core
    pinning (macOS does not allow it) and no control over performance vs efficiency cores.
    Expect run-to-run variation of roughly ±10% in throughput.
  - Heap allocation from `std::map`, `std::list` and the returned trade vectors is part of every
    number; it is exactly what the week 3 object pool should remove.
