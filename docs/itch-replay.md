# ITCH 5.0 market data replay

How the order book is rebuilt, one message at a time, from a real day of Nasdaq data: every
order that was added, executed, cancelled, deleted or replaced in AAPL (or any other Nasdaq
stock) on 30 December 2019. The [README](../README.md) has the overview and quick start; this
page has the reference detail.


The order book is rebuilt, one message at a time, from a real day of Nasdaq data: every order
that was added, executed, cancelled, deleted or replaced in AAPL (or any other Nasdaq stock) on
30 December 2019.

## Motivation

A matching engine tested only on synthetic orders can be correct and still be untested against
what real books do: tens of thousands of resting orders, a few hot price levels, millions of
cancels, intraday halts and an opening and closing cross. Replaying Nasdaq's own order-by-order
feed gives the book a realistic workload and a strong correctness check. Every execution, cancel
and delete in the feed names an order that must already be resting with enough shares, so a
mistake in the book shows up as a reference error almost immediately. It is also the workload
the performance work is measured on.

## Financial terms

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

## Nasdaq TotalView-ITCH 5.0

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

## Supported message types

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

## Historical replay versus live matching

| | Live matching (`add_limit`, `add_market`, `modify`) | Historical replay (`add_resting`, `reduce`, `cancel`, `replace`) |
| --- | --- | --- |
| Who decides trades | this book: an incoming order matches resting ones | the exchange already did; the feed reports the result |
| Crossing order | trades immediately | rests as given (never matched); a crossed book is counted, not fixed |
| Execution | generated by `match()` | applied by reference (`E`/`C` name the resting order) |
| Errors | invalid input rejected | returned as an explicit `ReplayResult` (`UnknownId`, `QuantityTooLarge`, ...) and counted |

Both sets of calls work on the same `OrderBook`, but replay never calls `match()`. Replay must
reproduce what happened, not decide what should have happened.

## Stock symbol and stock locate filtering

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

## System architecture

```
                         +-----------------------------+
 12302019.NASDAQ_ITCH50  |  Streaming Reader           |  GzipFileSource (zlib or zlib-ng) or
 .gz  (3.3 GiB) -------> |  itch_stream.hpp            |  RawFileSource; FrameReader: framing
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

## Build and replay

Requires CMake 3.20+, a C++20 compiler and zlib (see the [README](../README.md#quick-start)). Get the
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

### Download and verify the data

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

## Example output and actual AAPL results

`./build/ob_itch_replay data/12302019.NASDAQ_ITCH50.gz --ticker AAPL`. This is real output,
abridged, from one run of the stage 2 build on one core of a Linux VM, before the performance
work; the same replay now takes 25.8 to 28.1 s from the `.gz` (see the README).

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

## Order book snapshots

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

## Error handling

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

## Time and space complexity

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
to 64 B of hash index (both grow by doubling); before stage 3 it was about 115 B of heap.

## Decode-only counter (`ob_itch_stats`)

`ob_itch_stats` decodes the file without building a book. It prints counts per message type,
stream problems, the directory size and, for `--ticker`, per-type counts and an
order-reference check. It is useful for validating a new file before replaying it.
