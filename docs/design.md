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
