# Testing

All tests use GoogleTest (fetched by CMake) and run under `ctest`. CI runs them in a plain
Debug build and with ASan/UBSan. Nothing in the default suite needs network access or market
data: ITCH inputs are hand-built binary fixtures (`tests/itch_fixtures.hpp`) run through the
real decoder.

```bash
cmake -S . -B build && cmake --build build -j
ctest --test-dir build --output-on-failure          # unit + synthetic integration tests
```

## 1. Unit tests: where each case is covered

| Case | Tests |
|---|---|
| Passive bid and ask insertion | `OrderBookReplay.AddRestingNeverMatchesEvenWhenCrossed`, `Replay.AddAndAddWithMpidInsertPassivelyWithIntegerPrices`, `Replay.CrossingAddDoesNotGenerateArtificialMatches` |
| FIFO ordering | `OrderBookReplay.AddRestingKeepsFifoWithinALevel`, `OrderBook.PriceTimePriorityAtSameLevel`, `OrderBookEdge.ManyOrdersAtOnePriceFillInArrivalOrder`, `OrderBookEdge.CancelsInsideLongQueueKeepFifoOfTheRest` |
| Multiple orders at one price level | `OrderBookReplay.DepthAggregatesBestLevelsFirst`, `Scenario.SameLevelExecutionsCancelsAndLevelRemoval` |
| Partial and full execution | `OrderBookReplay.ReduceKeepsTimePriority`, `OrderBookReplay.ReduceToZeroRemovesOrderAndEmptyLevel`, `Replay.ExecutionReducesAtTheRestingPriceAndKeepsPriority`, `Replay.FullyExecutedOrderIsRemoved` |
| Execution at a different trade price (`C`) | `Replay.ExecutionWithPriceKeepsTheExecutionPriceSeparate`, `Scenario.SameLevelExecutionsCancelsAndLevelRemoval` |
| Partial cancellation and full deletion | `Replay.PartialCancelThenFullCancelThenDelete`, `OrderBook.CancelRemovesOrderAndEmptyLevel` |
| Replacement at the same and different prices | `OrderBookReplay.ReplaceAtSamePriceStillGoesToTheBack`, `OrderBookReplay.ReplaceRekeysMovesAndLosesPriority`, `OrderBookReplay.ReplaceOnlyOrderInLevelToNewLevel`, `Replay.ReplaceInheritsSideTakesNewRefPriceSizeAndLosesPriority` |
| Replacement priority loss | `Replay.ReplaceEvenAtTheSamePriceLosesPriority`, `Scenario.ReplacementsLosePriorityAtTheSameOrADifferentPrice` |
| Duplicate and unknown references | `OrderBookReplay.AddRestingRejectsDuplicateAndInvalidOrdersExplicitly`, `OrderBookReplay.ReplaceRejectsExplicitlyAndLeavesTheBookUnchanged`, `Replay.BadReferencesAreCountedAndLeaveTheBookUnchanged`, `Scenario.BadMessagesLeaveAKnownBookUnchanged` |
| Invalid reduction quantities | `OrderBookReplay.ReduceRejectsUnknownTooLargeAndZeroExplicitly`, `Scenario.BadMessagesLeaveAKnownBookUnchanged` |
| Empty price-level removal | `OrderBookReplay.ReduceToZeroRemovesOrderAndEmptyLevel`, `OrderBook.CancelRemovesOrderAndEmptyLevel`, `Scenario.SameLevelExecutionsCancelsAndLevelRemoval` |
| Stock symbol filtering | `tests/stock_filter_test.cpp` (19 tests, incl. the `HeaderFirst.*` skip tests, the AAPL/NVDA isolation scenario and a 3,000-event interleaving property test), `Ticker.*`, `Symbol.*`, `Resolve.*`, `Filter.*`, `tests/symbol_directory_test.cpp` |
| Snapshot generation | `tests/book_snapshot_test.cpp` (fields, CSV, trading date, before/after boundary), `ReplayDriver.SnapshotTimes*` |
| Market-state-aware validation | `Replay.LockedAndCrossedAreSplitByMarketPhase`, `Filter.ExecutionDuringAHaltIsFlagged`, `Filter.TradingStateFollowsTheSelectedStockOnly`, `Scenario.MarketPhaseAndTradingStateAreTakenFromTheFeed` |

Also covered: the decoder (`tests/itch_test.cpp`), error reporting and `--strict`
(`ReplayDriver.*`), statistics (`ReplayStatistics.*`), and the live matching engine
(`tests/order_book_test.cpp`).

Measurement tools (Stage 3, `tests/replay_timing_test.cpp`, 11 tests): `LatencyHistogram`
buckets and percentiles (exact below 64 ns, within one 1/32-wide bucket above, never
under-reporting), `TimedSource` passing bytes through unchanged, and `ReplayTimingHooks.*`:
turning `--timing` on, even sampling every frame, leaves the replay report and the book
identical, and the sample counts add up (decoded plus header-only skips equals the sampled
frames; `--validate-all` decodes every frame).

Header-first filtering (Stage 3, `HeaderFirst.*` in `tests/stock_filter_test.cpp`): a day with
two interleaved stocks gives the same report, statistics and book with and without
`--validate-all`; a bad side byte in the other stock's message is a decode error only with
`--validate-all`; a wrong length is a decode error either way.

Raw input (Stage 3, `RawFileSource.*` in `tests/itch_test.cpp`): a raw file scans to the same
frames as the gzip of the same bytes, a cut-off raw file ends in a truncated frame, and a
missing file is reported by `open_itch_file`.

Reader thread (Stage 3, `tests/threaded_source_test.cpp`, 6 tests): `ThreadedSource` delivers
exactly the inner source's bytes for every combination of inner read size, chunk size and
ring size tried (down to 1-byte chunks); bytes read before an error arrive first, then the
error with the inner message; destroying it mid-stream does not hang; and a replay through it
equals a direct replay. CI runs the suite under ThreadSanitizer (`-DOB_TSAN=ON`).

Allocation guard (Stage 3, ctest `replay_alloc_guard_ticker` and
`replay_alloc_guard_all_symbols`): `ob_itch_synth` writes a small synthetic ITCH day (50
stocks, 200,000 order messages, an opening book that takes every book to its working size),
and `ob_replay_bench --max-late-allocs 0` fails if replaying its second half makes even one
heap allocation, in one-ticker and all-symbols mode. Allocation counts do not depend on the
machine, so this runs in every build, sanitizers included.

Performance guard (Stage 3, CI job `perf-guard`, Release): replays a 4M-message synthetic day
in memory (one ticker, all symbols, decode only) with `--max-ns-per-frame` and
`--max-late-allocs 0`, and runs `ob_benchmark --max-ns-per-op`. The time limits are about 4x
the development VM's numbers, so they catch gross regressions without failing on a noisy
shared runner. Both tools exit 4 when a limit is broken.

## 2. Synthetic integration tests (`tests/replay_scenarios_test.cpp`)

Each test is a fixed ITCH message sequence with a final book worked out by hand. It runs
through the whole pipeline: BinaryFILE framing, a 5-byte-chunk `MemorySource` (so frames
straddle reads), the decoder, the stock filter and the replay engine. Book invariants are
checked after every message, and the result is asserted level by level.

The example from the brief (`Scenario.BriefExample`):

```text
A  Buy  #100  100 @ $150.00
A  Sell #101  200 @ $150.05
E  30 from #100                      -> #100 has 70
X  20 from #101                      -> #101 has 180
U  #100 -> #102, 50 @ $150.02        -> #100 gone, #102 bid 50 @ 150.02 (side inherited)

Asserted: best bid 150.02 x 50, best ask 150.05 x 180, #100 removed, #101 and #102 active,
2 active orders, exactly one level per side (the 150.00 level is gone).
```

The other scenarios cover several orders on one level (full and partial executions, a full
cancel, a delete that empties a level, `C` at a different price, `F` joining a level), the
priority loss of a replacement at the same and at a different price (observed by sweeping the
replayed book with a live market order), bad references and quantities leaving a known book
unchanged, and the market phase and halt state taken from the feed.

## 3. Real market-data integration test (`tests/itch_data_test.cpp`)

It replays a complete AAPL day from the Nasdaq sample file and checks:

- **Symbol resolution.** The locate comes from the file's own Stock Directory, maps back to
  AAPL, and has no invalid entries. On 2019-12-30 it is 13, and there are 8,906 symbols.
- **Decoding and replay.** The feed ends cleanly with 0 decode errors. Every decoded message is
  counted exactly once (market-wide, other stocks, held, or AAPL). System events arrive in the
  order O S Q M E C.
- **Structural consistency.** A full `check_invariants` runs every 100,000 AAPL messages and at
  the end. The book is never crossed during regular hours.
- **No order-reference errors.** There are 0 unknown references, over-executions, duplicates
  or invalid adds, and every A/F/E/C/X/D/U message received was applied.
- **Sensible snapshots** at 09:30, 12:00 and 16:00. Both sides have orders, bid < ask, the
  spread is between $0.0001 and $1.00, prices are between $50 and $500, levels are strictly
  ordered, the top levels sum to no more than the side total, and the 12:00 book is busier
  than the 09:30 one.
- **Reproducible statistics.**
  - Two independent replays of the first 5M frames give identical counts and identical full
    depth.
  - For 2019-12-30, the run must also match the values recorded from earlier runs: message
    counts by type, shares, book modifications, peak 27,110 live orders at
    15:59:58.236007857, 0 orders at the end, and the three snapshots.

Result on the sample file (2019-12-30): **7 of 7 pass**, 80 s in total on one core of the
device VM.

### Getting the data and running the test locally

The data is never committed: `.gitignore` excludes `data/`, `*.gz` and `*.itch`. Download and
verify the file as described in [itch-replay.md](itch-replay.md#download-and-verify-the-data). It is
`data/12302019.NASDAQ_ITCH50.gz`, 3,524,013,057 bytes, from emi.nasdaq.com. Then run either:

```bash
# A: run the test binary directly (built with the other tests)
ITCH_DATA_FILE=data/12302019.NASDAQ_ITCH50.gz ./build/itch_data_tests

# B: through ctest, under the "data" label (not registered by default, so `ctest` stays fast)
cmake -S . -B build -DOB_DATA_TESTS=ON            # -DOB_ITCH_DATA=/other/path.gz for another file
cmake --build build -j && ctest --test-dir build -L data --output-on-failure
```

Without the file, every data test reports SKIPPED with the path it looked for, so CI and fresh
clones stay green. For a different trading day, everything except the recorded-value test runs;
that test needs values recorded from the 2019-12-30 file.

### What these tests do and do not prove

They show that the replay is **internally consistent**:

- Every reference in the feed resolves.
- No execution or cancel exceeds the resting size.
- The book's data structures stay valid.
- The book does not cross during regular hours.
- The prices are plausible for AAPL.
- The results do not change between runs.

That is strong evidence that the message mapping is right, because a wrong mapping (for
example, a replace that loses the side, or a missed delete) quickly produces unknown references
or crossed books.

They do **not** independently prove that the rebuilt book matches Nasdaq's historical book.
There is no external reference here, such as vendor depth snapshots, Nasdaq's own top-of-book
(BBO) records or a consolidated tape. An error that is consistent with itself, such as a
uniform price-scale mistake or a systematically wrong side, could pass the structural checks.
The price-range check and the recorded values narrow this down, and the recorded values only
protect against regressions from today's behaviour, not against a mistake present from the
start. Proving historical accuracy would need a comparison with an independent source. One
example is checking the rebuilt best bid and offer against Nasdaq's published BBO, or against
a trades-and-quotes file, at sampled times.
