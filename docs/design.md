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

### 2026-12-14: ITCH 5.0 streaming decoder, stage 1 (`include/orderbook/itch*.hpp`)
- **Context:** week 2 rebuilds a book from Nasdaq's 30 Dec 2019 TotalView-ITCH 5.0 file
  (3.3 GiB gzip, 7.7 GiB raw). Before any book work, the bytes have to be decoded correctly and
  every anomaly counted. Sources: Nasdaq's *TotalView-ITCH 5.0* spec (message tables, data
  types) and Nasdaq's *BinaryFILE 1.00* spec (file framing).
- **File format, confirmed rather than assumed:** the first decompressed bytes are
  `00 0C 53 ...` (length 12, a System Event) then `00 27 52 ...` (length 39, Stock Directory).
  That is BinaryFILE: a 2-byte big-endian payload length that does not count itself, then the
  ITCH message. There is no MoldUDP64/SoupBinTCP header in the file. BinaryFILE says a
  zero-length message marks the end of the session; this file has none: its last message is
  System Event `C` (end of messages) at 20:05:00, and the frames consume exactly
  8,251,407,909 bytes, the whole decompressed file.
- **Options considered:** decompress to disk and `mmap` the 7.7 GiB file (fastest to parse, but
  needs the disk space and a separate step); load everything into memory (rejected: the task
  forbids it and it needs 8 GB of RAM); stream with zlib through a fixed buffer (chosen).
- **Choice and why:**
  1. **Three layers, each testable alone.** `ByteSource` produces bytes (`GzipFileSource` uses
     zlib's `gzread`; `MemorySource` feeds tests). `FrameReader` cuts the stream into frames in
     one 1 MiB buffer, sliding the unfinished tail to the front before each refill, so memory
     stays flat (7.5 MB peak RSS for the whole day). `decode()` turns one payload into a struct.
     Tests swap the gzip file for memory and even feed one byte per read to split every frame.
  2. **Explicit bounds checks.** `BigEndianReader` checks every read against the payload size
     with an overflow-safe test (`offset <= size && width <= size - offset`) and sets a sticky
     failure flag instead of reading past the end. `decode()` also compares the payload length
     with the spec length first, so a short or long message is classified before any field read.
  3. **Problems are counted separately, never dropped.** Truncated = known type but fewer bytes
     than the spec; malformed = known type with extra bytes or an impossible field value (side
     not `B`/`S`, printable not `Y`/`N`); unsupported = type byte not in the spec. A frame cut
     off at the end of the data and a corrupt/cut gzip stream are stream-level errors, reported
     on their own. A cut gzip is reported as an error, not as a clean end of file.
  4. **Replace (`U`) changes the order's identity.** The original reference number dies and the
     new one is used by every later message, so the counter's order check erases the old ref and
     inserts the new one. A message that still uses the old ref is flagged as an unknown ref.
  5. **`C` keeps the execution price and the printable flag.** Non-printable executions are later
     included in a bulk cross print, so volume totals must leave them out to avoid counting the
     shares twice; the counter keeps the two totals apart.
  6. **Prices stay raw `uint32` Price(4)** (4 implied decimals, $291.52 = 2,915,200). Converting
     to the book's tick type is a stage 2 decision.
- **Result (real file, local only):** `./build-rel/ob_itch_stats data/12302019.NASDAQ_ITCH50.gz
  --ticker AAPL`, Release build, Apple M3 Pro: 268,744,780 messages in 20.1 s (411 MB/s
  decompressed, 13.4 M msgs/s, zlib inflate is the bottleneck), 7.5 MB peak RSS. 0 truncated,
  0 malformed, 0 unsupported, 0 timestamp regressions, 18 message types seen, 8,906 Stock
  Directory symbols. Book messages: A 117,145,568, F 1,485,888, E 5,722,824, C 99,917,
  X 2,787,676, D 114,360,997, U 21,639,067. AAPL is stock locate 13: 698,744 adds, 60,203 E,
  340 C (306 printable, 34 non-printable), 1,467 X, 654,457 D, 96,968 U; every E/C/X/D/U
  referred to a live order and no order was left open at the end of the day.
- **Known limitations:** trade, cross, NOII and other non-book messages are length-checked and
  counted but only their header is decoded. The order check is bookkeeping (ref -> shares
  left), not a book: no price levels or priority yet. Unit tests use hand-built fixtures, so
  CI never sees the real file; the real-file run above is manual.

### 2026-12-16: ITCH replay into the order book, stage 2 (`include/orderbook/itch_replay.hpp`)
- **Context:** rebuild one stock's book from the decoded ITCH stream. ITCH is a record of what
  already happened at the exchange, so the book must apply events, never decide them.
- **Options considered:** drive the existing `add_limit` / `modify` (rejected: `add_limit`
  matches a crossing add and would invent trades; `modify` takes a new total, not the shares
  removed, and rejects zero); a separate replay-only book (rejected: duplicates the data
  structure); a few small passive calls on the existing `OrderBook` (chosen).
- **Choice and why:**
  1. **New `OrderBook` calls, nothing existing changed.** `add_resting` (insert at the back of
     the level, no matching), `reduce` (subtract shares in place so FIFO priority is kept; remove
     at zero; reject unknown ids, zero and more than remains, book unchanged), `find` (side,
     price, remaining shares by id), `depth` (top N levels) and `check_invariants` (O(n) audit:
     every index entry points at the right list node, no empty levels, no zero-size orders).
  2. **The ITCH order reference is the `OrderId`.** The existing `unordered_map` index already
     gives O(1) average lookup by reference, so E/C/X/D/U never scan the book.
  3. **Prices stay integers.** One book tick is one unit of ITCH Price(4) ($0.0001), so
     `to_ticks` only widens `uint32` to `int64`.
  4. **`U` = delete the original + passive add** of the new ref, price and shares on the
     original's side (the message carries no side). The replacement joins the back of its level,
     so it loses priority even at an unchanged price. A bad `U` (unknown original, new ref live,
     zero price/shares) leaves the original untouched.
  5. **`C` reduces the resting order at its own display price**; the execution price goes into
     a separate `Execution` record (with the printable flag) and is never written into the book.
  6. **Problems are counted, not fatal**, and the book is left unchanged by any rejected message.
     Locked (bid == ask) and crossed (bid > ask) are counted per market phase, taken from System
     Event `Q` (market open) and `M` (market close), rather than asserted.
- **Result (real file, local only):** `ob_itch_replay data/12302019.NASDAQ_ITCH50.gz --ticker
  AAPL --check-every 10000`, `g++ -O2`: 268,744,780 frames in 53 s. AAPL counts match stage 1
  exactly (A 695,972 + F 2,772 = 698,744 adds, E 60,203, C 340, X 1,467, D 654,457, U 96,968);
  every message applied with 0 reference problems, 152 invariant checks with 0 failures, the book
  was never locked or crossed in any phase, and 0 orders were left at 20:05:00. All 340 `C`
  executions were at a price different from the resting price.
- **Known limitations:** one ticker per run. `volume_at` and `depth` walk each level (fine at
  AAPL's book size; the week 3 level/pool redesign addresses it). Snapshots are by message count,
  not wall-clock time.

### 2026-12-16: Replay API on `OrderBook`: explicit results, `replace`, no extra allocations
- **Context:** the replay calls must stay apart from live matching, report every rejected
  message precisely, and not allocate or copy more than the data structure needs.
- **Mapping of the requested operations to the existing API (no duplicates):**
  `insertPassive` -> `add_resting`; `reduceQuantity` -> `reduce`; `cancelOrder` and
  `deleteOrder` -> the existing `cancel` (they are the same operation on this book);
  `replaceOrder` -> new `replace`; `findOrder` -> `find`; `bestBid`/`bestAsk` -> the existing
  `best_bid`/`best_ask`; `getDepth` -> `depth`. `modify` stays the *live* cancel-replace: it may
  match, so replay never calls it.
- **Choices:**
  1. **One result enum, `OrderBook::ReplayResult`**, for `add_resting`, `reduce` and `replace`:
     `Ok`, `Removed`, `UnknownId`, `DuplicateId`, `InvalidPrice`, `ZeroQuantity`,
     `QuantityTooLarge`. Validation runs before any change, so a rejection leaves the book as it
     was.
  2. **Separation from matching:** the replay calls never reach `match()`; `add_resting` has its
     own insert path instead of `add_limit`. Both families share the same levels and index, so a
     replayed book can still be traded against in tests.
  3. **`replace` reuses memory:** it `splice`s the existing list node to the back of the new level
     (no node allocation, no copy, iterators stay valid) and re-keys the index entry with
     `unordered_map::extract` / `insert` (no hash-node allocation). Only a brand-new price level
     allocates a map node. Replace at the same price still goes to the back (loses priority).
  4. **Fewer hash lookups:** `add_resting` uses one `try_emplace` for the duplicate check and the
     insert (was `contains` + `operator[]`); `reduce` to zero erases through the iterator it
     already found (was a second lookup through `cancel`).
  5. **`find` returns `const Order*`** (no copy; valid until the next change to the book).
     `depth` has an overload that fills a caller-owned vector, so periodic snapshots stop
     allocating once the vector has capacity.
- **Complexity** (n resting orders, L price levels on the side touched, k orders in one level):

  | Operation | Time | Allocation |
  | --- | --- | --- |
  | `add_resting` | O(log L) map + O(1) avg hash | list node + hash node; map node only for a new level |
  | `reduce` (partial) | O(1) avg | none |
  | `reduce` (to zero), `cancel` | O(1) avg hash + O(log L) map find | none (frees node; frees level if empty) |
  | `replace` | O(1) avg hash + O(log L) map (find old level, find/insert new) | none unless the new price is a new level |
  | `find`, `contains` | O(1) avg | none |
  | `best_bid`, `best_ask` | O(1) (`map::begin`) | none |
  | `depth(side, d)` | O(d + orders in those d levels) | none with the out-parameter form once it has capacity |
  | `volume_at` | O(log L + k) | none |
  | `check_invariants` | O(n) average | none (error string only on failure) |

  Space is O(n + L): per order one `std::list` node (24-byte `Order` + 2 pointers) and one hash
  node (key + 24-byte `Locator` + next pointer) plus bucket array; per level one map node. The
  `log L` map steps and the per-level walk in `depth`/`volume_at` are what the week 3 design
  (price-indexed level array, cached level totals, intrusive lists in a pool) removes.

### 2026-12-16: Background: one file, many books; tickers vs stock locates
- **One file, many securities.** A TotalView-ITCH file is the whole Nasdaq feed for a day:
  8,906 securities in the 30 Dec 2019 file, with their messages interleaved in time order. Each
  security has its own, independent limit order book. An AAPL order can only rest in, execute
  in, or be cancelled from AAPL's book; it can never touch the NVDA or MSFT book. A replay
  must therefore route every order message to exactly one book.
- **Ticker vs stock locate.** The ticker (`AAPL`) is the security's name: an 8-byte,
  space-padded ASCII field. The stock locate is a 2-byte unsigned integer Nasdaq assigns to the
  security for one trading day and announces in that day's Stock Directory (`R`) messages.
  Every later message for the security (A/F/E/C/X/D/U, trades, halts, ...) carries only the
  locate, at byte offset 1 of the common header; add messages also repeat the ticker.
- **Why a number.** Hundreds of millions of messages a day (268.7 M in this file) are routed by
  this field. A 16-bit integer is 2 bytes on the wire instead of 8, compares in one
  instruction, and can index an array directly (65,536 slots), so routing costs one load
  instead of hashing or comparing a string. It is the same idea as an exchange's internal
  instrument id.
- **Never hard-code a locate.** Locates are assigned per day and are not stable across days or
  files. The code reads them from the file being replayed. In the 30 Dec 2019 file (from
  `ob_itch_directory`, 2 s, stopping at the open): AAPL 13, AMZN 393, MSFT 5,291, NVDA 5,708,
  TSLA 7,992 (8,906 symbols, locates 1..8,906). On this day they are simply the symbols in
  alphabetical order (`A` = 1, `AA` = 2, ...), which is exactly why they move between days:
  one listing or delisting shifts every later code.
- **Isolation, checked on the real file:** `--ticker NVDA` resolves to 5,708 and applies 456,374
  NVDA messages while skipping 268,279,490 messages of other stocks, with 0 unknown references,
  0 invariant failures, never locked or crossed, and an empty book at the close. AAPL (13) and
  MSFT (5,291) give the same clean result.

### Step 4.1: decoding Stock Directory (`R`) messages
- `decode()` (stage 1) already decodes `R` (39 bytes): stock locate is a big-endian `u16` at
  offset 1, the Stock field is `alpha<8>` at offset 11, followed by market category, financial
  status, round lot size, and the rest of the spec's fields (`StockDirectory` in `itch.hpp`).
- `trim_symbol()` removes the right padding (`"AAPL    "` -> `"AAPL"`); `normalize_ticker()`
  trims and upper-cases what a user types so the two compare equal.
- `StockDirectoryIndex` maps symbol -> locate (first entry wins, duplicates counted).
- `ob_itch_directory FILE [SYMBOL ...] [--csv FILE] [--full-day]` prints a day's mapping. It
  stops at the market open (System Event `Q`), when every listed security already has its
  entry, so it reads only the first few million messages.
- Test `Ticker.StockDirectoryLocateIsTwoBytesBigEndianAndSymbolIsSpacePadded` uses locate 5,291
  (`0x14AB`) so a one-byte or little-endian read would fail.

### 2026-12-16: Stock symbol filtering and an all-symbols mode
- **Context:** replay must work for any ticker given on the command line, never assume AAPL's
  locate (13 in this file), and optionally rebuild every stock at once.
- **Choice and why:**
  1. **Split the per-stock logic from the filtering.** `SymbolBook` = one `OrderBook` + its
     counters; it applies whatever message it is handed. `FeedState` tracks what every mode
     needs (Stock Directory, market phase, timestamp). `Replayer` (one ticker) and
     `MultiReplayer` (all stocks) only decide which `SymbolBook` a message goes to.
  2. **Resolve by stock locate from the file.** The ticker is normalised (`normalize_ticker`:
     trim, upper-case, 1 to 8 printable ASCII) and compared with `trim_symbol` of each `R`
     message's padded 8-byte Stock field. The first matching entry sets the locate. Messages
     before that entry, and every message with another locate, never reach the book (counted as
     `other_stock_messages`). Locate 0 is market-wide and never routed to a book.
  3. **Unknown ticker.** Superseded by step 4.4 below: the run no longer stops at the open by
     default.
  4. **All symbols: array dispatch.** Stock locate is 16-bit, so `MultiReplayer` keeps
     `vector<unique_ptr<SymbolBook>>` with 65,536 slots (512 KB of pointers) and routes each
     message with one index, no hash or string compare. A book is created on its `R` message; a
     second `R` for a used locate is counted and ignored, and messages for a locate with no
     entry are counted and skipped.
- **Result (real file, local only):** `--ticker aapl` resolves to locate 13 and gives exactly
  the stage 2 numbers; `--ticker Msft` resolves to locate 5,291 (1,221,477 messages, 0 problems,
  never locked or crossed, 0 orders left at the close); `--ticker AAPX` stops at the open after
  6.7 M frames (1.7 s) and suggests `AA`, `AAAU`, `AAL`, ... Exit codes 0, 0, 3.
- **Known limitations:** the all-symbols run holds every stock's live orders in memory at once
  (each order costs a list node plus a hash node); its full-day numbers are still to be
  recorded here.

### 2026-12-16: Step 4.2: normalising fixed-width symbols (`normalize_symbol`)
- **Why it is needed.** ITCH alpha fields are fixed width, left-justified and right-padded with
  spaces, so AAPL arrives as the 8 bytes `"AAPL    "`. A user, a config file or another data
  source says `"AAPL"`. Compared byte for byte the two differ in length and content, so `==`
  is false; as `unordered_map` keys they hash to different buckets, so a lookup with one form
  never finds an entry stored with the other. The failure is silent: the replay would just
  report "ticker not found" or, worse, build an empty book. The fix is one canonical form,
  padding removed, used everywhere a symbol is stored or compared.
- **What it does.** `normalize_symbol(const Symbol&)` returns `{symbol, status}`. The symbol is
  a `string_view` into the 8-byte field (no allocation) with the trailing spaces removed:
  `"AAPL    "` -> `"AAPL"`, `"ABCDEFGH"` (no padding) unchanged. Because it views its input,
  the field must outlive the result (ASan caught a test that broke this with a temporary).
- **Explicit handling of bad fields.** Instead of guessing, it returns a status and an empty
  symbol: `Empty` (all spaces), `LeadingSpace` (not left-justified), `EmbeddedSpace` (text
  after the padding started, `"AB  CD  "`), `InvalidCharacter` (outside printable ASCII
  `!`..`~`: NUL padding, tabs, DEL, UTF-8 bytes). Valid symbols keep the punctuation real
  listings use; in this file 605 of 8,906 have one: `-` (485, preferred shares such as
  `ABR-A`), `.` (46, `AGM.A`), `+` (43, `ACEL+`), `=` (27), `*` (8), `^` (3). None has an inner
  space.
- **Where bad fields go.** `StockDirectoryIndex::add` now returns `Added`, `Duplicate` or
  `InvalidSymbol` and never registers an invalid one; `ob_itch_stats` reports the count (and
  exits 2 if it is not 0), `ob_itch_directory` prints the first few, and both replayers count
  them and never create or route to a book for a stock they cannot name.
  `StockDirectoryIndex::locate` also ignores right padding in its argument, so `"AAPL    "`
  finds AAPL. User input goes through `normalize_ticker` (trim, upper-case, same character
  rule), so both sides reach the same form.
- **Real file:** 0 invalid Stock fields in the 30 Dec 2019 directory (8,906 entries).

### 2026-12-16: Step 4.3: `SymbolDirectory` (replaces `StockDirectoryIndex`)
- **Context:** stage 1's `StockDirectoryIndex` was a one-way `symbol -> locate` map that kept the
  first entry for a symbol and called every other case a "duplicate". It is renamed and extended
  rather than duplicated (`include/orderbook/symbol_directory.hpp`).
- **Data structures:** `std::unordered_map<std::string, std::uint16_t>` (ticker -> locate) and
  `std::unordered_map<std::uint16_t, std::string>` (locate -> ticker). The reverse map is what
  lets a conflict be detected (a second symbol claiming a used locate) and lets reports and the
  all-symbols mode name a stock from the locate a message carries.
- **Operations** (snake_case, as in the rest of the code):

  | Requested | Here | Missing entry |
  | --- | --- | --- |
  | `registerSymbol(symbol, locate)` | `register_symbol(symbol, locate)`, `add(const StockDirectory&)` | - |
  | `getLocate(symbol)` | `locate(symbol)` | `std::nullopt` |
  | `getSymbol(locate)` | `symbol(locate)` (a `string_view` into the directory) | `std::nullopt` |
  | `containsSymbol(symbol)` | `contains(symbol)` | `false` |
  | `clear()` | `clear()` | - |

- **Duplicates and conflicts are explicit** (`RegisterResult`): `Added`; `AlreadyRegistered`
  (same pair again, harmless); `SymbolConflict` (symbol already has another locate);
  `LocateConflict` (locate already has another symbol); `InvalidSymbol` (empty, over 8,
  space or non-printable); `InvalidLocate` (0, reserved for market-wide messages). Anything but
  `Added` leaves both maps untouched, so they always mirror each other exactly. The replayers
  create or select a book only on `Added`: a stock whose identity is ambiguous never gets
  messages, and two stocks can never share a book.
- **Complexity.** A hash-map lookup hashes the key (O(k) for a k-character symbol, k <= 8, so
  effectively constant) and then searches one bucket. With a reasonable hash and the load
  factor kept at or below 1 by rehashing, a bucket holds O(1) entries on average, so
  `locate`, `symbol`, `contains` and `register_symbol` are O(1) average. The worst case is
  O(n) when many keys collide in one bucket, which needs adversarial keys. Insertion is
  amortised O(1): an occasional rehash is O(n) but happens geometrically rarely. Symbols fit
  `std::string`'s small-string buffer, so making a lookup key does not allocate. Memory is O(n)
  for n symbols (two nodes per symbol, about 9,000 per day). None of this is on the per-order
  hot path: the replayers resolve the locate once and then route by the 16-bit locate (an
  integer compare, or a direct array index in `MultiReplayer`).
- **Reset per trading day.** `ReplaySink::reset()` clears the directory, phase, counters and
  books; `replay()` calls it first because one source is one trading day and its locates mean
  nothing for another day. A test replays two days where locate 13 is AAPL on day 1 and AAL
  on day 2, and checks nothing from day 1 survives.

### 2026-12-16: Step 4.4: ticker from the command line, resolved once, reported missing late
- `ob_itch_replay FILE --ticker AAPL|NVDA|MSFT|...` normalises the argument, stores it in the
  `Replayer`, and resolves it when its Stock Directory message is `Added` to the directory.
- **Cached identifier.** After resolution the replayer holds the 16-bit locate; each of the
  268.7 M messages is routed by `h.stock_locate != locate` (one integer compare). The string is
  compared only for `R` messages (8,906 per day), never per order event.
- **No premature "missing".** Earlier the tool stopped at the market open (System Event `Q`)
  if the ticker was still unknown. That is a guess: a security listed during the day gets its
  directory entry then. The default is now to read the whole feed and report a missing ticker
  only at the end, when no more directory messages can arrive. `--stop-at-open` keeps the
  quick behaviour as an explicit choice.
- **Clear errors, nonzero exit.** The reason is printed on stderr and kept distinct:
  not in the feed after a full read (exit 3); not in the first N frames with `--limit`
  (exit 3, "more may follow"); not by the open with `--stop-at-open` (exit 3); the feed ended
  early, truncated or a gzip error (exit 2). Similar symbols are suggested in each case.

### 2026-12-16: Step 4.5: filtering market events
- **Pipeline** (the "replay engine" of the step is `SymbolBook`, which owns the `OrderBook`):
  `replay()` reads frames in feed order -> `decode()` -> `Replayer::on_message` (filter) ->
  `SymbolBook::apply` -> `OrderBook`. Nothing is reordered or batched, so the book sees the
  feed's own order.
- **Market-wide first, independent of the filter.** System Event (`S`, locate 0) and Stock
  Directory (`R`) messages go to `FeedState` before any stock filtering. Every System Event
  is kept with its time (`'O'` start of messages, `'S'` system hours, `'Q'` market open, `'M'`
  close, `'E'`, `'C'` end of messages); `Q`/`M` set the market phase used to label
  locked/crossed counts. A message with locate 0 is never counted as "another stock".
- **Stock-specific: read locate, compare, skip or forward.** Once resolved, the cached 16-bit
  locate is compared with each message's locate; others are counted and skipped, matches go
  to `SymbolBook::apply`: A/F `add_resting`, E/C/X `reduce`, D `cancel`, U `replace`.
- **`H` (Stock Trading Action) is now decoded** (25 bytes: Stock at 11, Trading State at 19,
  Reserved at 20, Reason at 21; a state other than `H`/`P`/`Q`/`T` is Malformed). The
  selected stock's book tracks its state and counts halts, pauses, quotation-only periods and
  resumes. Orders may be entered and cancelled during a halt, so the book keeps applying them;
  an execution while halted or paused is applied (ITCH says it happened) but flagged.
- **Messages before their stock's directory entry.** Previously they were dropped, which would
  lose history: an add dropped there turns every later execute/delete of it into an "unknown
  ref". Now a message whose locate has no entry yet is held (`PendingMessages`, per locate,
  in arrival order, with the market phase it arrived in). When the entry arrives: for the
  selected ticker the held messages are applied first, in order, then the stream continues;
  for another stock they are dropped and counted. The buffer is bounded (1,000,000 messages by
  default); overflow is counted and makes the run's exit code nonzero. A locate that the
  directory already gives to another stock is skipped at once, never held.

### 2026-12-16: Step 4.6: component responsibilities
- **Target:** NASDAQ ITCH file -> Streaming Reader -> ITCH Parser -> Symbol Directory / Stock
  Filter -> Replay Engine -> OrderBook, with Nasdaq-specific logic kept out of `OrderBook`.
- **What already matched:** the reader (`itch_stream.hpp`), the parser (`itch.hpp`), the
  directory (`symbol_directory.hpp`) and the book were separate, and `order_book.hpp` includes
  only `types.hpp`: the `orderbook` library builds and its tests run without zlib or any ITCH
  header.
- **What was mixed, and the fix:** `itch_replay.hpp` held the filter, the per-stock engine,
  the pending buffer, feed state and the driver in one 380-line file, under names that did not
  say which role each played. Split by role, behaviour unchanged:
  - `replay_engine.hpp/.cpp`: `ReplayEngine` (was `SymbolBook`), `ReplayStats`, `Execution`,
    `to_ticks`. The **Adapter**: it adapts the ITCH message interface to the `OrderBook`
    interface (A/F -> `add_resting`, E/C/X -> `reduce`, D -> `cancel`, U -> `replace`,
    Price(4) -> ticks, order ref -> `OrderId`). It is a concrete class: there is one protocol, so
    an abstract "feed adapter" interface would be an abstraction with a single implementation.
  - `stock_filter.hpp/.cpp`: `StockFilter` (was `ReplaySink`), `SingleStockFilter` (was
    `Replayer`), `AllStocksFilter` (was `MultiReplayer`), `FeedState`, `PendingMessages`. The
    one interface kept (`StockFilter`) has two real implementations and lets `replay()` drive
    either.
  - `itch_replay.hpp/.cpp`: only `replay()`, the driver connecting reader -> parser -> filter.
  - `normalize_ticker` moved next to `SymbolDirectory`; the shared `header_of` helper became the
    parser's `message_header()`.
  - `OrderBook` comments no longer describe its calls in ITCH terms; they point to
    `ReplayEngine` for the mapping.
- **Not changed:** no new layers or interfaces beyond the split; same tests (134) pass; the
  real-file AAPL replay gives identical numbers.

### 2026-12-16: Step 4.7: end-to-end stock filtering tests (`tests/stock_filter_test.cpp`)
- **Core scenario:** `R AAPL=42`, `R NVDA=87`, `A AAPL #1001 100`, `A NVDA #1002 500`,
  `E 30 from #1001`, `X 50 from #1002`. Replaying AAPL leaves exactly one live order, #1001 at
  70 shares, and no #1002. The stream is also fed one message at a time and the AAPL book (order
  count plus full bid and ask depth) is compared before and after every NVDA message; the
  execution listener fires only for locate 42. NVDA replay of the same bytes is the mirror image.
- **Edge cases covered:** padded symbols on the wire and from the user, 1-char and full 8-char
  tickers, unknown tickers (nothing resolves, nothing is touched), invalid tickers rejected before
  replay, orders with no directory entry held (not applied) and replayed once the entry arrives,
  duplicate directory entries, conflicting mappings (first mapping wins, both conflicts counted),
  locates reassigned between two replay sessions (AAPL and NVDA codes swapped on day 2),
  system events taking the market-wide path once (single and all-stocks filters).
- **Interleaving property test:** 3,000 random A/D/U/E events for three stocks (fixed seed).
  Each stock's book after the mixed stream must equal its book after a stream containing only
  its own events, and the `AllStocksFilter` result for every stock.
- All replays use a 5-byte chunked `MemorySource` and `check_every = 1`, so frame reassembly and
  book invariants are checked on every message. 150 tests pass under GCC, GCC+ASan/UBSan and
  Clang.

### 2026-12-16: Step 4.8: multi-symbol replay (memory, scaling, parallelism)
- **Already in place:** `AllStocksFilter` (`--all-symbols`) keeps one independent `ReplayEngine`
  (and so one `OrderBook`) per stock locate and routes each stock message by its header locate.
  It is sequential. Step 4.7's interleaving test checks that every book built from the mixed
  stream equals the same stock replayed alone.
- **Container: `vector<unique_ptr<ReplayEngine>>` indexed by locate, not
  `unordered_map<uint16_t, OrderBook>`.** The key is a 16-bit integer assigned densely
  (1..8906 here), so a direct-address table is the simplest hash: one array index per message,
  no hashing or probing, and at most 65,536 slots (512 KiB of pointers). `unique_ptr` keeps each
  book at a fixed address, so references and the per-book index stay valid as books are added.
  An `unordered_map` would also work, but would add a hash and a probe to every message.
- **Memory, measured** (GCC 13 / libstdc++, 64-bit):
  - Per resting order, about 115 B of heap: one `std::list` node (32 B `Order` + 16 B links) and
    one `unordered_map` index node (8 B key + 24 B locator + 8 B link), plus bucket array. Malloc
    headers bring it to roughly 140-150 B in RSS.
  - Per price level: one `std::map` node holding an empty `std::list`, about 80 B.
  - Per stock: `sizeof(ReplayEngine)` = 2,520 B (mostly `ReplayStats` counters); 8,906 stocks
    cost about 22 MB even with empty books.
  - Real file (throwaway scan of A/F/E/C/X/D/U over all 268.7 M frames): **peak 1,924,078 live
    orders at 15:56**, 414,433 at the open, 0 at the end. 8,892 stocks have orders. The largest
    single-stock peak is 37,068 (AMZN), the median is 120 and the 99th percentile is 1,922.
  - Measured all-symbols replay of the first 100 M frames (to 11:07, 1.76 M orders resting):
    **max RSS 304 MB**, 95 s, one core. The day's peak should land near 0.33 GB. Memory is
    O(live orders + levels + stocks), independent of the number of messages.
- **Scaling:** each message costs O(1) average for the index plus O(log L) for the level map.
  Throughput in the single-threaded run was about 1.05 M messages per second. A read and decode
  of the whole file alone takes about 63 s, and the all-symbols replay about 4 minutes, so roughly
  three quarters of the time is book work. Load is very skewed: QQQ alone had 1.13 M messages
  in the first 100 M frames, and SPY, IWM, TQQQ and AMD between 0.6 and 0.9 M each.
- **Parallelism (not implemented; sequential correctness comes first):**
  - Stocks are independent. Order refs are unique for the day and `U` keeps the stock, so no
    message touches two books. Sharding by locate gives identical per-book results, provided
    each book still sees its messages in feed order.
  - Shape: one reader thread (gunzip, framing, decode, directory, system events) feeding N
    workers, each owning a fixed set of locates, through single-producer single-consumer queues
    carrying batches of decoded messages. Each worker owns its books, stats and pending buffer, so
    the books need no locks. System events go to every worker in stream order.
  - Shard assignment: `locate % N` is unbalanced given the skew above. Better: assign by
    expected message count (the previous day's count, or a re-balance when a book is idle).
  - Limits: gunzip is single-threaded and sets the floor (about 63 s of the run), so a
    replay-plus-books speed-up tops out near 4x however many workers are added (Amdahl). A
    pre-decompressed file or a parallel inflate would lift it.
  - Cross-book views (a market-wide snapshot at time T, top-N totals) need a barrier: the reader
    inserts a marker into every queue and the snapshot is taken when all workers reach it.

### 2026-12-16: Step 5: historical replay application (`ob_itch_replay`)
- **Kept:** the app stays `apps/itch_replay.cpp` built as `ob_itch_replay`, the same
  `apps/<name>.cpp` -> `ob_<name>` convention as `ob_itch_stats` and `ob_itch_directory`.
  Streaming (GzipFileSource + FrameReader, 1 MiB buffer), the stage 1 decoder, sequential
  replay, the final summary and the CMake target were already in place.
- **Added to the library** (all usable without the CLI, and tested):
  - `ReplayEngine` names every problem it counts (`ReplayProblem`, `BookProblem`: kind, message
    type, time, locate, ref, symbol) and reports it to an optional listener. `StockFilter`
    gained `problem_count()` and the filters a `problem_listener`.
  - `ReplayOptions`: `on_decode_error` (frame number, type byte, length, status, reason),
    `stop_on_error` (strict), `snapshot_times_ns` + `on_snapshot_time`, `progress_every` +
    `on_progress`. `ReplayReport`: `replay_problems`, `stopped_on_error` + `stop_reason`,
    `snapshots_taken` / `snapshots_missed`, `complete()`.
  - `parse_time_of_day` / `format_time_of_day`.
- **Snapshot-time semantics:** the snapshot for T is the book after every message stamped
  <= T, taken just before the first message stamped after T. A time after the last message is
  taken at the end only if the whole feed was read; after `--limit`, a stop or an error it is
  reported as missed, because the book at T is unknown.
- **Strict mode** stops at the first malformed frame, the first message counted as a replay
  problem, or the first failed invariant check. Without it these are counted and the replay
  carries on, so a whole day can be audited in one pass. Truncated or corrupt input always
  ends the replay (nothing after it can be framed) and exits 2.
- **Real file:** `--ticker AAPL --strict --depth 10 --snapshot-times 09:30,12:00,16:00` exits 0
  in 70 s. AAPL had 835 orders resting at 09:30 (best 289.53 / 289.74), 21,657 at 12:00
  (290.45 / 290.49) and 27,106 at 16:00 (291.63 / 291.73). Peak memory 11.5 MB. A file cut
  to 3 MB exits 2 with "unexpected end of file" on stderr.

### 2026-12-16: Step 7: order book snapshots (`book_snapshot.hpp`)
- **Before or after?** A snapshot for T is the book **after** every message stamped <= T and
  before any message stamped > T. The driver takes it when the first message stamped after T
  arrives (from any stock, so a quiet stock still gets its snapshot on time), or at the end of
  a complete feed. Chosen because "the book at 09:30" should include an event stamped exactly
  09:30:00.000000000; the snapshot also records the stock's last update time, so the gap to T
  is visible (AAPL: 09:29:59.999343538 for the 09:30 snapshot).
- **Time source:** only decoded ITCH timestamps (ns since midnight, Eastern). `--snapshot-times`
  accepts 24-hour and AM/PM forms; both become ITCH-scale nanoseconds.
- **Trading date:** ITCH messages have none. Taken from the Nasdaq file name (`MMDDYYYY.` prefix,
  validated as a calendar date) or `--date YYYY-MM-DD`; a warning if neither gives one.
- **Fields:** trading date, snapshot time, kind (time / every), symbol, locate, last update,
  best bid and ask, spread (ask - bid; negative if crossed), live orders total and per side,
  levels and total shares per side (`OrderBook::side_summary`, O(orders on the side), computed
  at snapshot time so the update paths keep no extra counters), and the top N levels (price,
  shares, orders).
- **CSV:** changed from one row per level (step 5) to one row per snapshot, with `depth` groups
  of bid and ask columns, so a snapshot's summary and levels sit on one line. Prices are exact
  dollar strings (`format_price`), never floating point.
- **Real file**, AAPL 2019-12-30 (`--snapshot-times "09:30 AM,12:00 PM,04:00 PM"`):

  | time | best bid | best ask | spread | live orders | bid shares | ask shares |
  |---|---|---|---|---|---|---|
  | 09:30 | 289.53 | 289.74 | 0.21 | 835 | 20,266 | 63,201 |
  | 12:00 | 290.45 | 290.49 | 0.04 | 21,657 | 1,487,047 | 528,273 |
  | 16:00 | 291.63 | 291.73 | 0.10 | 27,106 | 2,177,901 | 1,126,043 |

### 2026-12-16: Step 8: replay statistics
- **Three message levels, kept apart and checked:** decoded messages (every frame that decoded)
  = market-wide (Stock Directory and every locate-0 message: System Event, ...) + other stocks
  (skipped) + held for a stock never resolved + the selected stock's messages. The summary
  prints `check: parts add up to decoded messages: yes`, computed from independent counters,
  so a routing bug shows up as `NO`. The stock's messages split into **order book
  modifications** (A/F/E/C/X/D/U that changed the book, counted by the engine when the
  `OrderBook` call succeeds) and messages with no book change (H, trades, NOII, rejected).
- **Operations:** received -> applied for adds, executions, cancellations, deletions and
  replacements (`ReplayStats::executions`, `partial_cancels` are new; adds, deletes and
  replaces existed).
- **Live orders:** peak (with the timestamp of the message that first reached it) and final.
  The engine updates the peak only after a modification, an O(1) compare. `AllStocksFilter`
  keeps a running total over all books from each apply's order-count delta, so its peak is the
  true market-wide peak, not a sum of per-stock peaks reached at different times.
- **Performance:** `std::chrono::steady_clock` around `replay()` (gunzip, framing, decoding,
  filtering and book updates; opening the file and printing are outside). Rates are this run's
  counts divided by this run's duration; nothing is estimated.
- **Real file** (device VM, one core):
  - `--ticker AAPL`: 268,744,780 decoded = 8,916 market-wide + 267,216,000 other stocks +
    1,519,864 AAPL; 1,512,179 modifications; peak 27,110 live orders at 15:59:58.236, 0 at the
    end; 0 unknown refs, 0 invariant violations; 70.7 s, 3.80 M decoded messages/s.
  - `--all-symbols --limit 30000000` (to 09:50): 28,553,040 modifications; peak 1,703,856
    live orders at 09:40:27; 20.6 s, 1.45 M decoded messages/s (1.38 M book modifications/s).

### 2026-12-16: Step 9: comprehensive tests
- Every listed unit case was already covered; `docs/testing.md` maps each to its tests.
- New `tests/replay_scenarios_test.cpp`: 5 deterministic ITCH sequences with hand-checked final
  books through the full pipeline, including the brief's example verbatim.
- New `tests/itch_data_test.cpp` (`itch_data_tests`): a whole AAPL day from the real file.
  Built always; skips without the file; registered with ctest only with `-DOB_DATA_TESTS=ON`
  (label `data`). 7/7 pass on 2019-12-30 in 80 s. `docs/testing.md` explains why internal
  consistency is not proof of historical accuracy.

### 2026-12-16: Steps 10-11: README section and code-quality review
- README: the market-data material is now one section, "Historical Market Data Replay"
  (motivation, terms, ITCH overview, message types, replay vs matching, locate filtering,
  architecture diagram, build/replay, data download, real AAPL output and results, snapshots,
  error handling, testing, complexity, limitations, future optimisations). Every number in it
  comes from a run recorded in this file or in docs/testing.md.
- Review of the branch against the step 11 list (clang-tidy bugprone/performance checks plus
  a manual pass). Fixed:
  - `[[nodiscard]]` on `OrderBook::add_resting`, `reduce` and `replace`: a `ReplayResult` can no
    longer be dropped silently. 32 test call sites that ignored it now assert `Ok`; 3 that
    deliberately accept any result say so with `(void)`.
  - `ReplayEngine` kept raw pointers to the caller's message header and problem listener after
    `apply()` returned (never read, but dangling). A scope guard now clears them on every exit.
  - Scenario tests built prices from `double` literals; replaced with an integer
    dollars-and-cents helper, so no price in the code base passes through floating point.
  - `snapshot_csv_row` built each row from ~40 temporary strings; it now appends into one
    reserved buffer (clang-tidy performance-inefficient-string-concatenation).
- Checked, no change needed: RAII for every resource (`GzipFileSource`, `FILE*` via
  `unique_ptr`, books via `unique_ptr`); no stock identifiers in library or app code (test
  fixtures and the recorded-value test only); `double` only for timing; streaming input; replay
  never calls `match()`; no threads; output does not depend on hash iteration order
  (`suggest()` sorts; books are visited in locate order). Backward compatibility: existing
  `OrderBook` and `replay()` signatures unchanged; `--snapshot-csv` still accepted; the snapshot
  CSV layout changed in step 7 (documented); `StockFilter` gained `problem_count()`, which only
  affects implementations outside this repo (there are none).

### 2026-12-17: Stage 3, step 0: replay measurement tooling (`--timing`, `ob_replay_bench`)
- **Context:** Stage 3 needs before/after numbers for the ITCH replay path, split by phase.
  Until now there was one wall-clock total (gunzip + decode + routing + book) and a synthetic
  benchmark of the live matching path only. Plan: `docs/performance-plan.md`, step 0.
- **Options considered:** a clock pair around every phase of every frame (exact, but 268.7 M
  frames x 4 clock reads adds seconds and distorts the result); a sampling profiler only (no
  per-message percentiles, platform specific); exact timing where it is cheap plus sampling
  where it is not (chosen).
- **Choice and why:**
  1. `TimedSource` wraps the input `ByteSource` and times every `read()`. That is where gunzip
     and file I/O happen, about 7,900 reads of 1 MiB per day, so the decompression time is
     exact at negligible cost.
  2. `replay()` takes an optional `ReplayTiming*`. Every Nth frame (default 64) it times
     `decode()` and `StockFilter::on_message()` separately into fixed-size log-linear
     histograms (`LatencyHistogram`: exact below 64 ns, 32 buckets per power of two above, so
     about 3%; no allocation per sample). Routed messages are also kept per ITCH type.
     Whole-run decode and book totals are estimated as (mean sample - mean clock overhead) x
     frames; framing and the loop are the difference. Off by default: the default path gains
     one predictable branch per frame.
  3. The clock steps in 41 ns on this VM (as on Apple Silicon), so most decode samples read 0
     or 41 ns. A single sample is meaningless at that scale, but the mean of many quantised
     samples is still unbiased. That is why estimates subtract the *mean* back-to-back overhead
     (about 23 ns here), not the median (41 ns). Percentiles are printed raw.
  4. `ob_replay_bench` loads N frames into memory once (outside timing), then runs 1 warm-up
     and R timed `replay()` calls through the production code path (`MemorySource` ->
     `FrameReader` -> `decode` -> filter -> engine -> book), each with a fresh filter built
     outside the timing. It refuses to report if any run's counts differ. With
     `--sample-every K` it adds one separate timing run, so sampling never perturbs the
     throughput runs. Modes: `--ticker`, `--all-symbols`, `--decode-only`.
- **Verification:** 182 unit tests (172 + 10 new) pass in Release and with ASan/UBSan;
  `benchmark_smoke` passes; the real-data test passes 7/7. On a 1.5 GB raw prefix, the AAPL
  snapshot CSV, the all-symbols summary CSV and both text summaries are byte-identical to the
  Stage 2 build (timing lines excluded). Default-path cost: AAPL replay of the prefix, 7
  alternating runs each, median 1.789 s before vs 1.806 s after, inside the run-to-run noise.
- **Result (Stage 3 baseline, before any optimisation):** device VM, Ubuntu 22.04 aarch64,
  4 vCPU, 3.9 GB, GCC 11.4 `-O3 -DNDEBUG`, compiled by hand with the CMake flags (no CMake on
  the VM). Primary-machine (M3 Pro) numbers still to be taken with the same commands.

  | Run | Result |
  | --- | --- |
  | `ob_itch_replay <day>.gz --ticker AAPL --timing` | 50.3 s total: **decompression + file reads 40.4 s (80%, exact, 204 MB/s out)**, decode about 4.9 s (10%), routing + book about 2.2 s (4%), framing + loop + timers 2.8 s (6%). RSS 13.6 MB |
  | `ob_replay_bench --decode-only --frames 20M --runs 5` | median **0.533 s** (0.532 to 0.541): 37.5 M frames/s, 26.6 ns/frame |
  | `ob_replay_bench --ticker AAPL --frames 20M` | median **0.709 s** (0.701 to 1.494): 28.2 M frames/s; 131,410 AAPL messages applied |
  | `ob_replay_bench --all-symbols --frames 20M` | median **8.79 s** (8.22 to 9.02): 2.27 M msgs/s, 440 ns/msg; 1,681,261 orders resting at the end; RSS 948 MB including the 646 MB buffer |
  | All symbols, timing run (every 64th frame) | routing + book **93%** (7.85 of 8.42 s), decode 4.6%, input 0.5%. Applied message latency p50 251 ns, p90 927, p99 1,631, p99.9 4,863 (raw samples) |
  | AAPL, same full-day timing run | applied message latency p50 211 ns, p99 1,471, p99.9 6,015 (23,957 samples); by type, p50: A 251, D 167, E 167, U 375 ns |

  Reading it: a single ticker is bound by gunzip (80% of the day); once the input is in
  memory, decode is about 27 ns/frame and AAPL's book is a small extra. All symbols are bound
  by the books: about 400 ns per applied message, with a long tail, against 27 ns to decode it.
  That matches the plan's order: step 1 (input) for single-ticker wall time, step 3 (book data
  structures) for all symbols.
- **Measurement limitations:** a shared VM (single runs vary up to 2x; medians of 5 were stable
  to about 1% in decode-only mode and about 10% in all-symbols mode); clock step 41 ns; the
  bench's RSS includes its input buffer; the full-day file is read from the host's folder.

### 2026-12-17: Stage 3, step 1a: gunzip on a reader thread (`--reader-thread`)
- **Context:** step 0 showed a single-ticker day spends about 80% of its time inside zlib
  (`ob_itch_replay --timing`: 40.4 of 50.3 s), with decode, routing and the book doing the
  other 10 s on the same thread. Faster inflate libraries are on hold (no new dependencies
  until Lan decides), so the first lever is overlap.
- **Options considered:** a lock-free single-producer single-consumer ring (no locks, but
  more code to get right, and the handoff happens only ~7,900 times a day, so a lock costs
  nothing measurable); a mutex + two condition variables over a ring of 1 MiB chunks (chosen);
  reading on the replay thread with read-ahead hints (does not move the CPU work of inflate).
- **Choice and why:** `ThreadedSource` wraps any `ByteSource`. The background thread is the
  only one to touch the inner source; it fills free chunks and publishes them under the lock.
  The consumer copies out of the chunk at the head and returns it when empty. Errors keep
  `GzipFileSource`'s contract: bytes before the error first, then -1 with the same message.
  The destructor stops and joins. Opt-in through `--reader-thread`, because the all-symbols
  results below were not conclusive.
- **Verification:** 6 new tests (188 unit tests); all pass in Release, ASan/UBSan and
  ThreadSanitizer (the 6 threaded tests run 3 times under TSan, clean). CI gains a TSan job.
  The AAPL snapshot CSV and summary on the 1.5 GB prefix, and the all-symbols summary on the
  first 50 M frames of the day, are identical with and without the thread.
- **Result (device VM, GCC 11.4 -O3, full day, `--ticker AAPL`, wall time):**

  | Pair | without | with `--reader-thread` |
  | --- | --- | --- |
  | 1 | 53.24 s | 44.72 s |
  | 2 | 58.75 s | 44.86 s |
  | 3 | 57.07 s | 42.83 s |

  Median 57.1 s -> 44.7 s, **about 22% less wall time**, at the same total CPU (46 to 49 s of
  user time either way). It is now bound by the input thread alone: with `--timing`, the
  replay thread waits 39 of 51 s for input. Note that the same unthreaded command took 50 s
  earlier the same day: this VM drifts by 10 to 15% over hours, which is why only
  back-to-back pairs are compared here.

  All symbols, first 50 M frames (book-bound, gunzip about 8 s): 36.8 -> 39.8 s, 39.5 -> 43.7 s,
  and 45.3 -> 30.9 s in a `--timing` pair. Mixed: the book thread's own time varied from 30 to
  35 s between identical runs, more than the 8 s that overlap could save. Measure on the M3 Pro
  before making it the default for either mode.
- **Next for decompression (needs Lan's decision):** a faster inflater (zlib-ng, ISA-L) would
  now cut the single-ticker wall time directly, since gunzip is the critical path.

### 2026-12-17: Stage 3, step 2 (part): decode straight into the output message
- **Context:** `decode()` filled a local struct, copied it into a local `Message`, then copied
  that into `out`: two copies of up to ~64 bytes per frame, 268.7 M times a day.
- **Choice:** each case now constructs its alternative in place with `out.emplace<T>()`.
  Every error path resets `out` to `std::monostate`, as before (the decoder tests check it).
- **Result:** `ob_replay_bench --decode-only --frames 10000000 --runs 7`, two alternating
  pairs: median 0.274 / 0.257 s before, 0.256 / 0.251 s after, so about 2 to 5% (25.1 to
  25.6 ns/frame). Small, and close to the noise.
- **Why the rest of step 2 waits:** with `--reader-thread`, decode already overlaps gunzip, so
  a faster decoder no longer shortens a single-ticker day; the input thread is the critical
  path. Header-first filtering (and its `--validate-all` question) only pays off after a
  faster inflater, which needs Lan's decision. Step 3 (the books, 93% of all-symbols time)
  comes first.

### 2026-12-17: Stage 3, step 3a/3b: order pool, intrusive FIFO levels, flat hash index
- **Context:** step 0 measured all-symbols replay as 93% routing + book (about 400 ns per
  applied message, against 27 ns to decode it). Every add allocated a `std::list` node and an
  `unordered_map` node; every delete freed both; every lookup chased a bucket pointer.
- **Options considered:** a third-party flat map (`boost::unordered_flat_map`,
  `ankerl::unordered_dense`: no new dependencies until Lan decides); `std::pmr` pool resources
  under the existing containers (keeps the node layout and pointer hops); an in-house pool +
  index (chosen).
- **Choice and why:**
  - Orders live in a `std::vector<Node>` pool, reused through a free list. A node is the
    `Order` plus prev/next pool indices and a pointer to its level (48 B).
  - Each level is `{head, tail, count}`: an intrusive FIFO through the pool. Levels stay in the
    same `std::map`s (best first); their nodes never move, so a pool node can point at its
    level, and a copy of the book re-points them (`relink_levels`). Moves keep the map nodes.
  - `detail::FlatIndex`: order id -> pool index, linear probing, power-of-two capacity, load
    at most 1/2, Fibonacci hashing (ITCH refs are nearly sequential), backward-shift deletion so
    no tombstones build up over a day. It only grows in `reserve_one()`, which runs before
    anything changes, so an allocation failure leaves the book unchanged (as before).
  - Public API and every documented guarantee unchanged: FIFO kept on reduce, priority lost on
    replace even at the same price, no allocation on replace unless a new level opens,
    explicit `ReplayResult`s, `find()` valid until the next change.
  - `check_invariants` now also checks prev links, level counts and tails, each node's level
    pointer, and that every pool node is either resting or on the free list.
- **Verification:** 5 new tests in `tests/order_pool_test.cpp` (193 unit tests): FlatIndex
  against `std::unordered_map` over 200,000 random inserts and erases on clustered keys; 60,000
  random replay operations against a naive reference model, invariants after every one and the
  full FIFO order of both sides compared every 2,000 (read by sweeping a copy with a market
  order); copies independent; freed nodes reused. Release and ASan/UBSan pass;
  `benchmark_smoke` passes; the real-data test passes 7/7 (recorded statistics unchanged). On
  the 1.5 GB prefix the AAPL snapshot CSV, the all-symbols summary CSV and both text
  summaries are byte-identical to Stage 2.
- **Result (device VM, GCC 11.4 -O3, back-to-back):**

  | Benchmark | before (step 2) | after | change |
  | --- | --- | --- | --- |
  | `ob_replay_bench --all-symbols --frames 20000000 --runs 5` | 8.875 s (8.64 to 12.78) | **5.794 s** (5.48 to 6.93) | -35%, 444 -> 290 ns/msg |
  | same, 10 M frames, two alternating pairs | 3.143 / 3.224 s | 2.434 / 1.923 s | -23% to -40% |
  | max RSS of that 20 M run, minus the 646 MB input buffer | 300 MB | 272 MB | -9% (1.68 M orders resting) |
  | `ob_benchmark` (live matching), default 1 M ops | 10.86 M ops/s, p99 291 ns | **17.25 M ops/s**, p99 209 ns | +59% |
  | `ob_benchmark --orders 1000000 --seed 1` | 10.84 M ops/s | 19.71 M ops/s | +82% |

  The full-file single-ticker time does not move: it is bound by gunzip (step 1).
- **What is left:** with `--timing`, all-symbols is still 91% routing + book, mean 415 ns per
  applied message (p50 251 ns). With 8,906 books and 1.7 M orders, most of that is cache
  misses: the book's map root, the `std::map` walk to the price level on every add (O(log L)
  pointer hops), the pool node and the index slot. Step 3c (levels in a contiguous sorted
  array) targets the map walk.

### 2026-12-17: Stage 3, step 3c: price levels in sorted arrays instead of `std::map`
- **Context:** after 3a/3b, all-symbols replay was still 91% routing + book. Every add walked
  a `std::map` to its price level (O(log L) node hops, each a likely cache miss across 8,906
  books), and every new level allocated a map node.
- **Options considered:** a price-indexed array per book (O(1), but ITCH prices run from
  $0.0001 to BRK.A's six figures, so the array would need a sliding window and a fallback); a
  B-tree (another dependency or a lot of code); a sorted `std::vector` per side with the best
  price at the back (chosen: simple, contiguous, and the top of the book is where the action is).
- **Choice and why:**
  - Each side is a `std::vector<{price, level index}>`: bids ascending, asks descending, so
    the best level is `back()` and an emptied best level is a `pop_back()`.
  - Lookups scan the last 8 entries from the back, then binary search the rest. A first
    version that only checked `back()` before a full binary search made the live-matching
    benchmark 10 to 20% slower (its adds land 0..49 ticks behind the best); the short scan
    removed that.
  - Levels live in their own pool with a free list; nodes refer to levels by index, so the
    book copies and moves with the defaults again (the 3b `relink_levels` copy constructor is
    gone).
  - All room (index, node pool, level pool, ladder) is reserved before any change, so an
    allocation failure still leaves the book unchanged.
  - `check_invariants` adds: ladders strictly ordered, each ladder entry's level holds that
    price, and every level is in use or free.
- **Verification:** all 193 unit tests (including the 60,000-operation differential test)
  pass in Release and ASan/UBSan; `benchmark_smoke` passes; the real-data test passes 7/7;
  AAPL snapshot CSV, all-symbols summary CSV and both text summaries on the 1.5 GB prefix are
  byte-identical to Stage 2.
- **Result (device VM, back-to-back, `ob_replay_bench --all-symbols`):**

  | Run | 3b (`std::map` levels) | 3c (sorted arrays) |
  | --- | --- | --- |
  | 20 M frames, 7 runs (first version, back() check only) | 5.735 s (min 5.45) | 4.809 s (min 4.24) |
  | 20 M frames, 7 runs (final, 8-entry scan) | 7.476 s (min 7.02) | **5.276 s** (min 4.24) |
  | `ob_benchmark` default, two alternating pairs | 17.28 / 17.48 M ops/s | 16.76 / 17.58 M ops/s |

  So **16 to 29% less time** for all symbols (and about 40% less than the 8.88 s Stage 2
  number from the same command earlier in the day), with live matching unchanged. Memory is
  unchanged within noise (918 vs 924 MB including the 646 MB input buffer).

### 2026-12-17: Stage 3, step 1b: zlib-ng as the inflate library (`OB_INFLATE`)
- **Context:** after step 1a a single-ticker day is bound by gunzip on the input thread. Lan
  approved new libraries on 2026-12-17.
- **Options considered:** zlib-ng (zlib-compatible streaming API, SIMD inflate for arm64 and
  x86, packaged by Homebrew); Intel ISA-L `igzip` (often faster on x86, needs nasm and autotools
  to build, a different API); libdeflate (whole-buffer only: the day is one 8.25 GB gzip
  member, so it cannot stream it). zlib-ng chosen.
- **Choice and why:**
  - zlib-ng's native API (`zng_gzopen`, `zng_gzread`, ...) behind a one-line macro in
    `src/itch_stream.cpp`. The native API, rather than its zlib-compat build, means it installs
    next to the system zlib without symbol clashes; zlib stays linked for the decoder tests,
    which write `.gz` fixtures.
  - CMake `OB_INFLATE`: `auto` (default: zlib-ng if `zlib-ng.h` and `libz-ng` are found, else
    zlib), `zlib`, or `zlib-ng` (fails if missing). CI keeps working without zlib-ng.
  - `inflate_library()` reports the library and version; `--timing` and `ob_replay_bench`
    print it, so a number can always be tied to the build.
- **Verification:** with zlib-ng (2.3.3, built from source with its `configure`, `-O2`, NEON
  and ARMv8 CRC enabled), all 193 unit tests pass, including the truncated and corrupt `.gz`
  tests, which must report the same statuses; the real-data test passes 7/7 (37.7 s); the AAPL
  summary of the full day is identical to the zlib build's, timing lines excluded.
- **Result (device VM, full day, `--ticker AAPL`, wall time):**

  | Build | plain | `--reader-thread` |
  | --- | --- | --- |
  | zlib 1.2.11 | 51.58 s | 45.83 / 42.62 s |
  | zlib-ng 2.3.3 | 35.19 / 34.14 s | **28.08 / 25.84 s** |

  Raw inflate alone (throwaway probe, whole file, 1 MiB reads): zlib 42.1 s (196 MB/s out),
  zlib-ng 30.9 s (267 MB/s), **27% less**. Against the Stage 2 behaviour (zlib, no thread),
  the AAPL day is now about **half the time**. The remaining wall time is the input thread's
  inflate plus file reads; the next lever would be a pre-decompressed file (question 2 in the
  plan, still unanswered) or parallel inflate (not possible for a single gzip member without an
  index).

### 2026-12-17: Stage 3, step 1c and step 2: raw `.itch` input and header-first filtering
- **Context:** after step 1b, gunzip still sets the pace of a single-ticker day. Lan approved
  keeping a decompressed copy of the day for benchmarks and skipping validation of messages
  the replay does not use (2026-12-17, questions 2 and 3 of the plan).
- **Raw input (1c):**
  - Stage 2 could already read a raw file, because `gzread` passes non-gzip bytes through, but
    it still copies them through zlib's buffers. `RawFileSource` reads with POSIX `read()`
    (retrying on `EINTR`) and asks the kernel for sequential read-ahead (`posix_fadvise`).
  - `open_itch_file()` picks the source from the first two bytes (`1f 8b` is gzip), so a file
    is never misread because of its name. All four apps use it.
- **Header-first filtering (2):**
  - Before decoding, the replay reads the type byte, the locate (bytes 1-2) and the timestamp
    (bytes 5-10). If the frame's length is the one its type requires, the filter gets a chance
    to skip it through `StockFilter::try_skip()`.
  - Only `SingleStockFilter` skips, and only once the ticker is resolved, and never locate 0
    (market-wide messages), `S` (system events) or `R` (the directory). A skipped frame counts
    as another stock's message and moves the snapshot clock, exactly as a decoded one did.
  - A wrong length is still a decode error, because the length check comes first.
  - The one change: a bad field inside another stock's message (a side byte of `X`, say) is
    no longer a decode error. `--validate-all` (both apps) restores full decoding of every
    frame. `--timing` reports the skips separately.
- **Verification:** 200 unit tests pass (55 + 35 + 110), including 3 `RawFileSource` tests, 3
  `HeaderFirst` tests and a timing test for `--validate-all`. On the first 48,058,456 frames
  of the day (raw file, `--limit`), the AAPL snapshot CSV (`--snapshot-every 500
  --check-every 1000`), the AAPL summary and the all-symbols summary CSV are byte-identical to
  the Stage 2 build, timing lines excluded; with `--validate-all` too. The full-day AAPL
  summary from the raw file equals the one from the `.gz`.
- **Result (device VM, Release, wall time):**

  | Run | Time |
  | --- | --- |
  | AAPL, first 48M frames, raw file: Stage 2 build | 10.83 s |
  | same, now (header-first) | **1.27 s** |
  | same, now with `--validate-all` | 2.25 s |
  | All symbols, first 48M frames, raw file: Stage 2 build / now | 38.42 s / **12.26 s** |
  | AAPL full day, `.gz`, zlib-ng: plain / `--reader-thread` | 28.91 s / 26.01 s |
  | AAPL full day, `.gz`, zlib, `--reader-thread` | 44.21 s |
  | AAPL full day, raw file, zlib-ng build: plain | 9.95 / 7.07 s |
  | AAPL full day, raw file, `--reader-thread` | **6.49 / 6.72 s** |
  | AAPL full day, raw file, `--validate-all` | 12.74 s |

  `ob_replay_bench --ticker AAPL`, 20M frames in memory: 0.726 s with `--validate-all`
  (36.3 ns/frame), **0.228 s** without (11.4 ns/frame), 3.2x.
  The raw full day is now bound by reading 8.25 GB from disk (about 1.25 GB/s; the VM has
  3.9 GB of RAM, so the file is never fully cached). Plan target 5 (under 15 s from a raw file,
  at least 40% less than Stage 2 from the `.gz`) is met: 26.0 s vs 51.6 s from the `.gz`
  (50% less), 6.5 s from the raw file.

### 2026-12-17: Stage 3, step 4: latency by message type, and allocation counts
- **Context:** plan target 7 asks for replay p99 per message type and a steady state with no
  per-message heap allocation.
- **Latency by type:** `--timing` (both apps) already keeps one histogram per ITCH type for
  messages applied to a book. Published here from `ob_replay_bench`, first 20M frames of the
  day in memory, Release, device VM. Raw samples in ns, each including one clock read (mean
  21 ns, step 41 ns, so anything under about 80 ns is at the clock's resolution):

  | AAPL, every frame sampled | n | p50 | p90 | p99 | p99.9 |
  | --- | --- | --- | --- | --- | --- |
  | decode | 140,323 | 42 | 42 | 83 | 125 |
  | header-only skip (other stocks) | 19,859,677 | 41 | 42 | 42 | 42 |
  | applied, all types | 131,410 | 85 | 295 | 799 | 1,375 |
  | `A` add order | 70,903 | 125 | 295 | 847 | 1,503 |
  | `D` delete | 45,749 | 83 | 167 | 423 | 1,007 |
  | `U` replace | 8,143 | 463 | 671 | 959 | 2,559 |
  | `E` executed | 5,079 | 83 | 167 | 423 | 847 |

  | All symbols, every 16th frame | n | p50 | p90 | p99 | p99.9 |
  | --- | --- | --- | --- | --- | --- |
  | decode | 1,250,000 | 42 | 42 | 83 | 85 |
  | applied, all types | 1,249,443 | 125 | 423 | 751 | 1,823 |
  | `A` add order | 502,095 | 167 | 335 | 671 | 2,431 |
  | `D` delete | 437,272 | 125 | 463 | 751 | 959 |
  | `U` replace | 109,159 | 251 | 639 | 1,007 | 1,791 |
  | `F` add order with MPID | 53,808 | 167 | 463 | 1,183 | 6,015 |
  | `X` cancel | 41,502 | 42 | 167 | 423 | 591 |

  `U` is the slowest because it is a delete plus an add, often at a new price level.
- **Allocation counts:** `ob_replay_bench` replaces the global `operator new` with a counting
  one and reports, for each timed replay, the allocations and bytes, and how many allocations
  came after the replay reached the middle of the buffer (noted at the first 1 MiB read past
  the middle, so it costs one load per MiB).
- **What it found:** the first numbers showed 733,842 allocations in the second half of the
  all-symbols run. A backtrace probe traced 86% of them to `OrderBook::check_invariants`, which
  runs once over every book at the end of each replay: it built a `std::string` naming each
  level and each order before checking them, even when nothing failed. The messages are now
  built only on failure. The check itself is unchanged.
- **Result (20M frames in memory, 3 runs, median):**

  | Mode | Before | After |
  | --- | --- | --- |
  | AAPL: allocations / in the second half | 22,617 / 4,725 | 17,892 / **0** |
  | All symbols: allocations / in the second half | 948,335 / 733,842 | 220,189 / 5,696 |
  | All symbols: median time | 6.414 s | **4.823 s** |
  | Decode only: allocations | 1 (the 1 MiB read window) | 1 |

  The remaining allocations, traced the same way, are all capacity growth: the order pool, the
  level pool and the ladders doubling, the index rehashing, and new books when a stock first
  appears. They happen when a book reaches a new high-water mark, not per message, and stop
  once the books reach their working size (the AAPL run's second half has none). The AAPL
  first-half allocations are mostly the stock directory (one entry per `R` message).
  All tests pass, and the all-symbols summary CSV on the 48M-frame prefix is unchanged.

### 2026-12-17: Stage 3, step 6: performance regression guard in CI
- **Context:** the gains of steps 1 to 4 should not quietly disappear. CI has no market data
  and runs on shared machines whose speed varies.
- **Options considered:** exact instruction counts (`perf stat` or valgrind; not available on
  GitHub's hosted runners without extra setup, and slow); tight time limits (flaky on shared
  runners); loose time limits plus checks that do not depend on the machine. The last chosen.
- **Choice:**
  - `ob_itch_synth` (built from the test fixtures) writes a deterministic synthetic ITCH day:
    K stocks, an opening book of L orders per stock at every price it will use, then N random
    adds, deletes, cancels, executions and replaces that never cross and never exceed L live
    orders per stock. So every book reaches its working size before the random flow starts.
  - `ob_replay_bench --max-ns-per-frame X --max-late-allocs N` and
    `ob_benchmark --max-ns-per-op X` exit 4 when a limit is broken.
  - ctest (every build, sanitizers included): `replay_alloc_guard_ticker` and
    `replay_alloc_guard_all_symbols`, 0 allocations allowed in the second half.
  - CI job `perf-guard` (Release): 4M-message day, 5 runs each.
- **Machine-independent part:** the allocation check. Getting it to 0 took two changes: the
  `FeedState` reserves room for the day's System Events (the closing three arrived after the
  midpoint and grew the vector), and the generator's opening book (without it, a book could
  meet its 33rd price level late in the run and grow its ladder, which is correct behaviour
  but not a steady state). Checked for seeds 1, 2, 3 and 7 at 200k and 1M messages: 0 late
  allocations in both modes, every time. Under ASan/UBSan too.
- **Limits (device VM, median of 5, 4M messages, 200 stocks):**

  | Run | Measured | CI limit |
  | --- | --- | --- |
  | one ticker (SYN0) | 18.6 ns/frame | 80 |
  | all symbols | 122.2 ns/frame | 500 |
  | decode only | 31.2 ns/frame | 120 |
  | `ob_benchmark --orders 2000000` | 54.0 ns/op | 200 |

  About 4x headroom, so a shared runner's noise does not fail the job. The time limits catch
  only gross regressions (several times slower); smaller ones show up in the numbers the job
  prints, not as failures. Per-message allocation always fails, whatever the machine.
  If the first CI runs show a different baseline, the limits should be retuned from them.
