# Stage 3: performance plan

Status: done so far (details and numbers in `docs/design.md`): step 0 (measurement tooling),
step 1a (reader thread, opt-in), step 1b (zlib-ng), step 1c (raw `.itch` input), step 2
(decode in place, header-first filtering), step 3a/3b/3c (order pool, flat index, level
arrays), step 4 (latency by message type, allocation counts), step 6 (CI guard). Not started:
3d and 5 (parallel all-symbols replay, optional).
Lan answered the open questions in section 7 on 2026-12-17: new libraries are fine (zlib-ng),
a decompressed copy of the day is fine for benchmarking, and messages the replay does not use
are no longer field-validated by default (`--validate-all` restores the Stage 2 behaviour).

Every optimisation below is a proposal to be measured before and after, and recorded in
`docs/design.md` using its template (context, options, choice, result).

## 1. Starting point

| | |
| --- | --- |
| Branch | `feature/performance-optimization`, created from `feature/itch-order-book-replay` (`8a612ab`) |
| Why that base | It is the Stage 2 work as 7 commits on top of `main` (`d1d85e7`) and is pushed to `origin`. The older PR branch `feature/itch-replay` (`31fc4dc`) has a **byte-identical tree** (`abe905c`) but forks from `main`'s parent, so it would drag a second copy of the history into Stage 3. |
| Working tree | Clean before the branch was created. No commits were rewritten; no other branch was touched. |

### 1.1 What the pipeline is made of (audit)

The brief names six components. This is where each one lives today:

| Component | Code | Notes |
| --- | --- | --- |
| OrderBook | `include/orderbook/order_book.hpp`, `src/order_book.cpp` | `std::map<Price, std::list<Order>>` per side + `std::unordered_map<OrderId, Locator>` index. Replay API: `add_resting`, `reduce`, `replace`, `cancel`. |
| MatchingEngine | `OrderBook::match` (same files) | There is no separate class. Live matching (`add_limit`, `add_market`, `modify`) is used by `ob_benchmark` and the unit tests; ITCH replay never calls it. |
| ReplayEngine | `replay_engine.hpp/.cpp` | ITCH -> OrderBook adapter, one per stock. Keeps `ReplayStats` (about 2.5 KB per stock). |
| ITCHParser | `itch.hpp`, `src/itch.cpp` (`decode`) | Decodes every frame into a `std::variant` `Message`, with bounds-checked big-endian reads. |
| Streaming reader | `itch_stream.hpp/.cpp` | `GzipFileSource` (zlib `gzread`, 1 MiB `gzbuffer`) -> `FrameReader` (1 MiB buffer, BinaryFILE framing). |
| Routing + driver | `stock_filter.hpp/.cpp`, `itch_replay.hpp/.cpp` | `SingleStockFilter` / `AllStocksFilter` behind a virtual `StockFilter`; `replay()` is the per-frame loop. |
| Benchmarks | `apps/benchmark.cpp` (`ob_benchmark`), the Performance block of `ob_itch_replay`, `ob_itch_stats` | `ob_benchmark` is synthetic and times the **live matching** path, not the replay path. `ob_itch_replay` reports one wall-clock number for gunzip + decode + routing + book together. |

Build and CI: `CMakeLists.txt` has `orderbook`, `itch`, `itch_replay` libraries, five apps, four
test binaries, an opt-in real-data test (`-DOB_DATA_TESTS=ON`), and `benchmark_smoke` as a
correctness smoke test. `.github/workflows/ci.yml` runs Debug builds only, with and without
ASan/UBSan. There is no Release job, no benchmark run in CI and no performance regression check.

### 1.2 Stage 2 verification (this audit)

Run on the device VM: Ubuntu 22.04, aarch64, 4 vCPUs, 3.9 GB RAM, GCC 11.4, `-O3 -DNDEBUG`
with the project's warning flags. The VM has no CMake and no network, so the targets were
compiled with the same sources, flags and link lines by hand, against GoogleTest 1.11 sources
(the repo pins 1.15.2 through FetchContent). Clang and the sanitizer builds were not re-run here.

| Check | Result |
| --- | --- |
| `ob_tests` | 50 / 50 pass |
| `itch_tests` | 32 / 32 pass |
| `itch_replay_tests` | 90 / 90 pass |
| `benchmark_smoke` (`--orders 20000 --seed 7 --sample-every 3`) | exit 0 |
| Total, as ctest counts it | **173 / 173** (matches the reported number) |
| Real-data test, `ITCH_DATA_FILE=data/12302019.NASDAQ_ITCH50.gz` | **7 / 7 pass**, 54.2 s, recorded statistics match |
| Warnings | none |

### 1.3 Baseline measurements (this audit, same VM)

Single runs unless a range is given. The data file sits in the connected host folder, so its
reads cross the VM boundary.

| Run | Result |
| --- | --- |
| `ob_itch_replay data/...gz --ticker AAPL` | **50.7 s**, 5.30 M decoded msgs/s, 11.6 MB max RSS, 1,519,864 AAPL messages, peak 27,110 orders at 15:59:58.236 |
| zlib `gzread` alone over the whole file (throwaway probe, same 1 MiB buffer) | 49.6 s, 8,251,407,909 bytes out, 166 MB/s |
| `ob_itch_stats` (gunzip + framing + decode, no book) | 48.5 s, 268,744,780 frames |
| **Raw, page-cached prefix**: first 1.5 GB decompressed (48,058,456 frames, to 10:08), so no gunzip and no disk | |
| - decode only (`ob_itch_stats`, 5 runs) | 1.37 to 1.85 s, median 1.47 s (about 33 M msgs/s) |
| - `--ticker AAPL` (5 runs) | 1.83 to 2.16 s, median 1.87 s (337,608 AAPL messages) |
| - `--all-symbols` (3 runs) | 26.8 to 28.1 s, median 27.6 s, 300 MB max RSS, peak 1,726,707 live orders, exit 2 (known) |

The earlier 70.7 s AAPL figure was taken on a different machine, so it is not compared with
these numbers. Stage 3 sets a fresh baseline per machine (section 3).

**What the numbers say, and how sure they are**

- **Single ticker is bound by gunzip.** The three full-file runs land within 48.5 to 50.7 s
  whether they decode and replay or only inflate. The 2 s spread is within run-to-run noise, so
  the decode and the AAPL book are not visible in the full-file total. Strong evidence.
- **Decoding is cheap but not free.** From memory, decoding every message costs about
  1.5 s per 48 M frames, roughly 8 s of CPU for the whole day. It only shows up once gunzip is
  faster or overlapped. Moderate evidence: the VM is noisy (±25% between identical runs).
- **One stock's book is negligible.** AAPL adds about 0.4 s to the decode-only time on the
  prefix. Weak evidence, because it is inside the noise.
- **All symbols are bound by the books.** About 26 of 27.6 s on the prefix is routing plus book
  work across 8,891 books and 1.7 M resting orders: about 1.8 M msgs/s, against 33 M msgs/s for
  decoding. Strong evidence. A profile is still needed to say which part of the book
  (`std::map` levels, `std::list` nodes, the `unordered_map` index, `ReplayStats`) dominates.

## 2. Existing performance-related code

Already in place and worth keeping:

- Fixed 1 MiB frame buffer with a sliding tail (`FrameReader`), and zlib's own 1 MiB `gzbuffer`.
- `decode` never allocates. Each read is bounds-checked against a payload whose length was
  already checked against the spec.
- Single-ticker routing is a 16-bit locate compare once the ticker is resolved. All-symbols
  routing is a direct-address table of 65,536 `unique_ptr<ReplayEngine>`.
- `OrderBook::add_resting` uses one `try_emplace` for duplicate check + insert. `replace` reuses
  the list node (`splice`) and the index node (`extract`), so it allocates only for a new level.
  `depth()` has an overload that reuses the caller's vector.
- `ob_benchmark`: pre-generated deterministic workload, warm-up pass, separate throughput and
  sampled-latency runs, preallocated sample storage, nearest-rank percentiles.

## 3. Measurement methodology

Every optimisation step uses the same procedure, so before and after numbers are comparable.

**Build.** Release (`-O3 -DNDEBUG`), same compiler and flags before and after; record the
compiler version, standard library, CPU model and OS with every result. No sanitizers, no
`-pg`. A profiling build adds only `-g -fno-omit-frame-pointer`.

**Machines.** Lan's Apple M3 Pro (primary, on mains power, other apps closed) and a Linux box
or VM (for `perf`). Results from different machines are never compared with each other.

**Repetitions.** Warm the page cache with one untimed run. Then 5 timed runs (3 for runs over
a minute). Report the median and the min to max range. A change counts as a win only if the
new median is below the old minimum, or after 10 more runs each if the ranges overlap.

**Separate the phases.** One total hides where the time goes. Stage 3 adds:

| Phase | How it is isolated |
| --- | --- |
| Decompression | Time spent inside `ByteSource::read`, accumulated by a thin timing wrapper. Cross-checked with the raw-input run below. |
| Framing + decode | Same loop, run from a pre-decompressed `.itch` file or from memory, without a sink. |
| Routing + book | Replay from memory minus decode-only from memory, and directly by a sampled timer around `StockFilter::on_message`. |
| Whole run | The existing `steady_clock` total, unchanged so old and new numbers stay comparable. |

**Inputs.**

1. The full 2019-12-30 file (`.gz`), for end-to-end numbers.
2. A decompressed prefix (the first 1.5 GB, through 10:08) held in memory, for decode and
   book work without I/O or gunzip. A whole-day raw file is 8.25 GB, which does not fit in the
   VM's RAM.
3. A deterministic **synthetic ITCH** stream generated in code (new), small enough for CI.

**Metrics.**

- Throughput: messages per second and ns per message, per phase.
- Latency: per-message apply time, sampled every K-th message into preallocated storage,
  p50 / p90 / p99 / p99.9 / max, overall and by message type. As in `docs/design.md`, the
  clock step (about 41.7 ns on Apple Silicon) and back-to-back read overhead are reported next
  to the numbers and not subtracted silently.
- Memory: max RSS (`/usr/bin/time -v` on Linux, `-l` on macOS), plus bytes per resting order.
- Allocations: a counting `operator new` in the benchmark binary, to prove "no heap
  allocation per message" claims.

**Profiling.** `perf record -g` and `perf stat` (cycles, instructions, cache and branch misses)
on Linux; Instruments Time Profiler on macOS; callgrind on a small input when exact instruction
counts are needed. Save the top 20 functions of each profile in the design log entry.

**Correctness gates (before any number is accepted).** All 173 tests, the ASan/UBSan job, the
real-data test 7/7, and byte-identical output against the baseline for:
`--ticker AAPL --snapshot-times 09:30,12:00,16:00 --output` (CSV), the AAPL summary, and the
`--all-symbols --summary-csv` file on the 1.5 GB prefix. Timing lines are excluded from the diff.

## 4. Optimisation sequence

Ordered by evidence first, then expected gain per unit of risk. Each step is its own commit
(or small series), measured on its own, and can be reverted on its own.

### Step 0. Measurement infrastructure (no behaviour change)

- `ob_itch_replay --timing`: phase breakdown (decompression, decode, routing + book), sampled
  per-message latency percentiles, and max RSS from `getrusage`.
- `ob_replay_bench` (new): loads N frames into memory once, then replays them several times
  through the real decoder, filter and engine, with the same warm-up and run structure as
  `ob_benchmark`. Modes `--ticker` and `--all-symbols`. Input from a raw file, from a `.gz`
  prefix, or from the synthetic generator.
- Synthetic ITCH generator (shared by tests and the bench): valid A/F/E/C/X/D/U/H sequences
  over many locates, with a fixed seed.
- First profiles of single-ticker and all-symbols runs, recorded in `docs/design.md`.

*Benefit:* every later step gets an honest before and after. *Risk:* timers perturb what they
measure; keep them off by default and sample. *Accept when:* the phase times add up to the
total within 5%, and the default output of `ob_itch_replay` is unchanged.

### Step 1. Decompression (single-ticker wall time)

1a. **Overlap inflate with the rest.** Run `gzread` on a reader thread that fills a small ring
of large buffers (a single-producer single-consumer handoff), so decode and the books run while
the next chunk inflates. For a single ticker it hides decode time (about 8 s of CPU); for all
symbols it hides gunzip (about 50 s) behind book work.

1b. **Faster inflate behind a CMake option**, `OB_INFLATE=zlib|zlib-ng|isal`, default `zlib`:
- zlib-ng in its zlib-compatible mode is a drop-in replacement for `gzread`.
- Intel ISA-L (`igzip`) is a streaming inflater with arm64 and x86 assembly.
- libdeflate is **not** a candidate for this path. It only decompresses whole buffers, and the
  day's file is one 8.25 GB gzip member, so it would need the whole output in memory.

1c. **Raw input.** Replaying an already decompressed `.itch` file already works (zlib passes
it through), but it still copies through `gzread`. Add a plain `read()` (or `mmap`) source for
raw files, and document the decompress-once workflow (8.25 GB of disk).

*Expected benefit:* single-ticker wall time drops from about 50 s towards whichever of
inflate and decode is slower. The usual claim is that zlib-ng and ISA-L inflate 2x or more
faster than zlib, but that has not been measured here yet. With raw input from a warm cache,
the AAPL day should be under 15 s, extrapolating from the prefix numbers.
*Risks:* thread lifetime and error propagation (a corrupt `.gz` must still end as
`SourceError` with the same message); new optional dependencies on CI and macOS; a different
inflater must produce identical bytes (it must, or it is a bug, so the gates catch it).
*Accept when:* the correctness gates pass for each `OB_INFLATE` value, truncated and corrupt
`.gz` tests still report the same statuses, and median single-ticker wall time improves by at
least 30% on the primary machine.

### Step 2. Decode and the per-frame loop (matters once step 1 lands)

- **Header-first filtering.** Read type, length and stock locate (fixed offsets 0..2) before the
  full decode. In single-ticker mode, frames of other stocks (about 99.4% of the file) skip
  field decoding. Market-wide types (S, R) and the selected locate are decoded as today.
- **Decode in place.** `decode` fills a local struct, copies it into a local `Message`, then
  copies that into `out` (after resetting `out`). Construct the alternative in `out` directly.
- **Fewer indirect calls per frame.** `replay()` makes two virtual calls (`on_message`,
  `problem_count`) and tests up to three `std::function`s per frame. Template the loop on the
  filter type, or batch the checks.

*Expected benefit:* decode-only throughput roughly 2x on the in-memory prefix (estimate).
*Risk (the important one):* today, every frame's fields are validated, for example a side byte
that is not `B` or `S` counts as `Malformed`. Skipping field decoding for other stocks would
stop counting those errors. It makes no difference on this file (0 malformed), but it changes
what `decode_errors` means. Proposal: keep the type and length checks for every frame, validate
fields only for frames that are routed, and add `--validate-all` to restore today's behaviour.
*Accept when:* decode error counts are identical on every fixture in `itch_test.cpp` under
`--validate-all`, the gates pass, and decode-only from memory improves by at least 25%.

### Step 3. Order book data structures (all-symbols wall time and memory)

Done one at a time, in this order, because each is independently measurable:

3a. **Order pool + intrusive FIFO.** `Order` nodes in a pooled array with a free list, and
prev/next indices instead of `std::list` nodes. Removes one heap allocation and free per add
and delete. One pool per book, or one per worker in step 5.

3b. **Flat hash index.** Replace `std::unordered_map<OrderId, Locator>` with an
open-addressing table (a small in-house one, or `boost::unordered_flat_map` /
`ankerl::unordered_dense` as a dependency), storing the pool index. Removes the second
allocation per order and a pointer hop per lookup. Also fold `on_execution`'s `find` + `reduce`
into one lookup.

3c. **Cache-friendly price levels.** `std::map` costs a node allocation and O(log L) pointer
chasing per new level. Candidates, picked by profile:
- a sorted `std::vector` of levels with the best price at the back (most activity is near the
  top of the book);
- a price-indexed window around the touch, with a map fallback for far-away prices.
ITCH prices range from fractions of a cent to BRK.A, so a single fixed array per book is not
an option.

3d. **Cached level and side totals**, so snapshots and `volume_at` become O(depth) instead of
O(orders). Snapshots are rare today, so this is low priority and only if the profile shows it.

*Expected benefit:* all-symbols replay of the prefix from memory at least 2x faster, and lower
bytes per resting order than today's ~115 B of heap (measured in Stage 2).
*Risks:* the replay API's guarantees (FIFO position kept on reduce, priority lost on replace,
no allocation on replace, explicit `ReplayResult`s) must hold exactly. The live matching path
(`add_limit`, `add_market`, `modify`) shares these structures, so `ob_benchmark` must not get
slower. Pointer stability: `find()` returns a pointer "valid until the next change", which a
pool keeps. Memory can rise if pools and tables are over-reserved per book across 8,906 books,
so size them by need.
*Accept when:* gates pass, `check_invariants` is rewritten for the new layout and still runs in
the data test, `ob_benchmark` throughput is not worse, all-symbols median improves by at least
30%, and max RSS does not rise by more than 10%.

### Step 4. Latency percentiles and allocation-free steady state

With steps 0 to 3 in place: publish p50/p99/p99.9 per message type for the replay path
(sampled), and prove with the counting allocator that the steady state makes no heap
allocation per message, apart from new books, pool growth and the pending buffer.

### Step 5 (optional). Parallel all-symbols mode

As designed in `docs/design.md` step 4.8: one reader thread (inflate, framing, decode,
directory, system events) and N workers, each owning a fixed set of locates, fed through SPSC
queues carrying batches. Assign locates by expected message count, not `locate % N`, because
the load is skewed (QQQ, SPY, IWM...). Cross-book views need a barrier marker.

*Expected benefit:* bounded by the reader. After steps 1 and 2 the reader should be well
under the book time, so 2 to 3x on 4 cores is plausible. Not measured.
*Risks:* nondeterminism. Per-book results are deterministic, but anything that spans books
(market-wide peak live orders and its timestamp, the order of problem reports on stderr) must
be merged by feed position, or documented as approximate. A ThreadSanitizer job is required.
*Accept when:* per-symbol summary CSV identical to the sequential run, TSan clean, and a
speed-up of at least 1.5x on 4 workers.

### Step 6. Benchmark regression guard

- A CI **Release** job that builds and runs `ob_benchmark` and `ob_replay_bench` on the
  synthetic ITCH stream.
- Wall time on shared GitHub runners is noisy, so it is printed but only fails on a large
  regression (median of 5 more than 25% slower than a stored baseline).
- The stable guard is an instruction count: `valgrind --tool=callgrind` (or `perf stat -e
  instructions`) on a small fixed input, failing on more than 5% growth. The baseline file is
  updated in the same PR as an intended change.

*Risk:* flaky CI if thresholds are tight; keep them loose and the instruction count primary.

## 5. Overall acceptance criteria for Stage 3

Correctness (all must hold at every step):
1. All unit tests and `benchmark_smoke` pass in Debug, Release and ASan/UBSan.
2. The real-data test passes 7/7 with the recorded statistics unchanged.
3. Snapshot CSV, AAPL summary and all-symbols summary CSV are byte-identical to the Stage 2
   baseline, timing lines excluded.
4. Public behaviour does not change by default: CLI flags, exit codes and output formats stay
   the same; new behaviour is opt-in (`--timing`, `--validate-all`, `OB_INFLATE`, threads).

Performance (on the primary machine, median of 5, Release):
5. Single-ticker AAPL day: at least 40% lower wall time than the Stage 2 baseline from the
   same `.gz` file, and under 15 s from a raw `.itch` file.
6. All-symbols replay of the 1.5 GB prefix from memory: at least 2x faster, max RSS not more
   than 10% higher.
7. Replay p99 per message published by type; steady state free of per-message heap allocation.
8. `ob_benchmark` (live matching) throughput not worse than its own Stage 2 baseline.
9. Every step has a `docs/design.md` entry with before, after, command, build and machine.

## 6. Out of scope for this plan

- The `--all-symbols` exit status. It currently exits 2 because 6 books cross briefly during
  regular hours. Whether that should only warn is Lan's decision and is not changed here.
- Matching semantics, the ITCH mapping and the error-reporting rules from Stage 2.
- Multi-day replay, network input, and validating the book against an external source.

## 7. Open questions

1. Is a new dependency acceptable for steps 1b and 3b (zlib-ng or ISA-L, and a flat hash map),
   or should everything stay in-house with only zlib?
2. Is a raw, decompressed copy of the day (8.25 GB) acceptable on the primary machine for
   benchmarking?
3. Should `--validate-all` be the default in step 2, giving up some speed to keep today's
   error-count semantics?
