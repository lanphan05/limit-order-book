#pragma once

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "orderbook/detail/flat_index.hpp"
#include "orderbook/types.hpp"

namespace ob {

// Baseline limit order book with price-time priority.
//
// Layout (Stage 3; the week 1 version used std::list levels and std::unordered_map):
//   - orders in a pooled array of nodes with a free list; each price level is an intrusive
//     FIFO through that pool
//   - each side is a sorted vector of price levels, best price at the back (levels pooled too)
//   - index: flat hash table, order id -> pool node, for O(1) cancel
//
// Not thread-safe. One book per symbol.
class OrderBook {
  public:

    // Adds a limit order. Crosses the spread first (as a taker), then rests any remainder.
    // Returns the trades it produced. Duplicate ids, non-positive prices (price <= 0) and zero
    // quantity are rejected (no trades, book unchanged).
    std::vector<Trade> add_limit(OrderId id, Side side, Price price, Quantity quantity);

    // Market order: matches against the opposite side until filled or the book is empty.
    // Any unfilled remainder is discarded (never rests).
    std::vector<Trade> add_market(OrderId id, Side side, Quantity quantity);

    // Removes a resting order. Returns false if the id is unknown.
    bool cancel(OrderId id);

    // Changes a resting order's price and/or remaining quantity. Returns the trades produced.
    //   - unknown id, new_price <= 0 or zero new_quantity: no trades, book unchanged
    //     (same validation rule as add_limit).
    //   - same price, same quantity: no-op, no trades.
    //   - same price, smaller quantity: edited in place; keeps its FIFO time priority
    //     (exchange behaviour, e.g. Nasdaq). No trades.
    //   - price change or quantity increase: cancel + add_limit with the same id and side.
    //     The order loses time priority (joins the back of its new level) and may match
    //     immediately as a taker if the new price crosses the spread.
    std::vector<Trade> modify(OrderId id, Price new_price, Quantity new_quantity);

    // --- Historical replay -------------------------------------------------------------------
    // For feeds that report events that already happened at an exchange. This class stays
    // protocol-neutral: the mapping from a specific feed (Nasdaq ITCH) to these calls lives in
    // ob::itch::ReplayEngine, never here. These calls never enter the matching engine (match()),
    // never produce trades and never move an order ahead of another. Every rejection leaves the
    // book unchanged and says why.

    enum class ReplayResult : std::uint8_t {
        Ok,               // applied; the order is resting
        Removed,          // reduce only: remaining quantity reached zero, order removed
        UnknownId,        // no resting order with this id
        DuplicateId,      // the (new) id is already resting
        InvalidPrice,     // price <= 0
        ZeroQuantity,     // quantity == 0
        QuantityTooLarge  // reduce only: more than the order has left
    };

    // Passive insertion (an order was added): appends the order to the back of its price level
    // without matching. The book may end up locked or crossed; the caller reports that. Rejects:
    // InvalidPrice, ZeroQuantity, DuplicateId.
    [[nodiscard]] ReplayResult add_resting(OrderId id, Side side, Price price, Quantity quantity);

    // Removes `quantity` shares from a resting order (an execution or a partial cancel).
    // The order keeps its FIFO position. At zero the order, and its level if now empty, is
    // removed (Removed). Rejects: ZeroQuantity, UnknownId, QuantityTooLarge.
    [[nodiscard]] ReplayResult reduce(OrderId id, Quantity quantity);

    // Cancel-replace: the order `old_id` is re-keyed to `new_id` and given a new price
    // and quantity on the same side. It moves to the back of its (new) level and so loses time
    // priority, even at an unchanged price. The list node and index entry are reused, so no
    // allocation happens unless the new price opens a new level.
    // Rejects: InvalidPrice, ZeroQuantity, UnknownId, DuplicateId (new_id already resting and
    // different from old_id).
    [[nodiscard]] ReplayResult replace(OrderId old_id, OrderId new_id, Price new_price, Quantity new_quantity);

    // Full deletion is cancel(id) above: one operation, not two names for it.

    // The resting order with this id, or nullptr. No copy. The pointer is valid until the next
    // call that changes the book.
    const Order* find(OrderId id) const;

    // One aggregated price level, for snapshots.
    struct LevelSummary {
        Price price;
        std::uint64_t quantity;  // total resting shares (64-bit: a level can exceed 2^32)
        std::size_t orders;
    };

    // Writes up to `levels` best price levels on one side, best first, into `out` (cleared
    // first). Reusing the same vector across calls avoids allocating once it has capacity.
    void depth(Side side, std::size_t levels, std::vector<LevelSummary>& out) const;
    // Convenience form that returns a new vector.
    std::vector<LevelSummary> depth(Side side, std::size_t levels) const;

    // Totals over a whole side, for snapshots. O(orders on that side): computed on demand so
    // the update paths keep no extra counters.
    struct SideSummary {
        std::size_t levels = 0;
        std::size_t orders = 0;
        std::uint64_t quantity = 0;  // total resting shares
    };
    SideSummary side_summary(Side side) const;

    // Full O(n) consistency audit for tests and debug runs: every index entry points at a list
    // node with the same id, side and price; every resting order is indexed and has quantity > 0;
    // no empty levels. Returns true if consistent; otherwise false and, if `error` is non-null,
    // a description of the first problem found. Does NOT check for a crossed book, which is a
    // property of the feed, not of the data structure.
    bool check_invariants(std::string* error = nullptr) const;

    // --- Queries (shared) ---------------------------------------------------------------------
    std::optional<Price> best_bid() const;
    std::optional<Price> best_ask() const;

    // Total resting quantity at a price on one side (0 if the level is empty).
    Quantity volume_at(Side side, Price price) const;

    std::size_t order_count() const { return index_.size(); }
    bool contains(OrderId id) const { return index_.contains(id); }

  private:
    // Stage 3 layout. Orders live in one pool of nodes, reused through a free list; each price
    // level is an intrusive FIFO through that pool (head/tail/prev/next are pool indices). Levels
    // live in a second pool. Each side is a "ladder": a sorted std::vector of {price, level}
    // with the best price at the back, so the best level is back(), and finding a level is a
    // binary search over contiguous memory instead of a std::map walk. Nodes refer to levels
    // by index, so the book copies and moves with the defaults. The index is a flat
    // open-addressing table from order id to pool node.
    static constexpr std::uint32_t kNil = UINT32_MAX;

    struct Level {
        Price price = 0;
        std::uint32_t head = kNil;  // oldest order (front of the FIFO); free list link when free
        std::uint32_t tail = kNil;  // newest order
        std::uint32_t count = 0;    // 0 only while the level is free
    };
    struct LevelRef {
        Price price;
        std::uint32_t level;
    };
    // Bids ascending, asks descending: the best price is always at the back.
    using Ladder = std::vector<LevelRef>;

    struct Node {
        Order order{};
        std::uint32_t prev = kNil;
        std::uint32_t next = kNil;   // also links the free list
        std::uint32_t level = kNil;  // kNil while the node is free
    };

    Ladder& ladder(Side side) { return side == Side::Buy ? bids_ : asks_; }
    const Ladder& ladder(Side side) const { return side == Side::Buy ? bids_ : asks_; }

    // Matches `taker` against the opposite side while prices cross (or always, for market).
    void match(Order& taker, Side book_side, bool is_market, std::vector<Trade>& trades);

    // Rests `order` at the back of its level. Strong guarantee: if an allocation throws, the
    // book is unchanged.
    void rest(const Order& order);

    // Room for one more order in the pool and the index, and one more level on `side` (may
    // allocate and throw; changes nothing else).
    void reserve_one(Side side);
    std::uint32_t alloc_node(const Order& order);  // after reserve_one(): never throws
    void free_node(std::uint32_t n);
    void link_back(std::uint32_t level, std::uint32_t n);
    void unlink(std::uint32_t level, std::uint32_t n);
    // The level at `price` on `side`, or kNil.
    std::uint32_t find_level(Side side, Price price) const;
    // The level at `price`, created (empty) if missing. After reserve_one(side): never throws.
    std::uint32_t level_at(Side side, Price price);
    // Removes `level` from its ladder and frees it, if it has no orders left.
    void drop_level_if_empty(Side side, std::uint32_t level);
    // Removes resting order `n` (index entry, node and, if it empties, its level).
    void erase(std::uint32_t n);

    Ladder bids_;
    Ladder asks_;
    std::vector<Level> levels_;
    std::uint32_t free_level_ = kNil;
    std::vector<Node> nodes_;
    std::uint32_t free_head_ = kNil;
    detail::FlatIndex index_;
};

}  // namespace ob
