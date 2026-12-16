#pragma once

#include <functional>
#include <list>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "orderbook/types.hpp"

namespace ob {

// Baseline limit order book with price-time priority.
//
// Week 1 design (deliberately simple, optimized in week 3):
//   - each price level is a FIFO std::list<Order>
//   - bids: std::map sorted high -> low, asks: std::map sorted low -> high
//   - index: order id -> (side, price, list iterator) for O(1) cancel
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
    //     (ITCH/NASDAQ behaviour). No trades.
    //   - price change or quantity increase: cancel + add_limit with the same id and side.
    //     The order loses time priority (joins the back of its new level) and may match
    //     immediately as a taker if the new price crosses the spread.
    std::vector<Trade> modify(OrderId id, Price new_price, Quantity new_quantity);

    // --- Historical replay (ITCH) -------------------------------------------------------------
    // These calls apply events that already happened at the exchange. They never match, so they
    // never produce trades.

    // Inserts an order at the back of its price level without matching (passive insertion).
    // The book may end up locked or crossed; that is reported by the caller, not prevented here.
    // Returns false, book unchanged, for a duplicate id, price <= 0 or zero quantity.
    bool add_resting(OrderId id, Side side, Price price, Quantity quantity);

    enum class ReduceResult : std::uint8_t {
        Reduced,      // shares removed, order still resting with the same time priority
        Removed,      // remaining quantity reached zero, order removed from the book
        UnknownId,    // no resting order with this id; book unchanged
        TooLarge,     // quantity is more than the order has left; book unchanged
        ZeroQuantity  // quantity == 0; book unchanged
    };

    // Removes `quantity` shares from a resting order (an execution or a partial cancel). The
    // order keeps its place in the FIFO. An order that reaches zero is removed.
    ReduceResult reduce(OrderId id, Quantity quantity);

    // The resting order with this id (side, price, remaining quantity), if any.
    std::optional<Order> find(OrderId id) const;

    // One aggregated price level, for snapshots.
    struct LevelSummary {
        Price price;
        std::uint64_t quantity;  // total resting shares (64-bit: a level can exceed 2^32)
        std::size_t orders;
    };

    // Up to `levels` best price levels on one side, best first.
    std::vector<LevelSummary> depth(Side side, std::size_t levels) const;

    // Full O(n) consistency audit for tests and debug runs: every index entry points at a list
    // node with the same id, side and price; every resting order is indexed and has quantity > 0;
    // no empty levels. Returns true if consistent; otherwise false and, if `error` is non-null,
    // a description of the first problem found. Does NOT check for a crossed book, which is a
    // property of the feed, not of the data structure.
    bool check_invariants(std::string* error = nullptr) const;

    std::optional<Price> best_bid() const;
    std::optional<Price> best_ask() const;

    // Total resting quantity at a price on one side (0 if the level is empty).
    Quantity volume_at(Side side, Price price) const;

    std::size_t order_count() const { return index_.size(); }
    bool contains(OrderId id) const { return index_.contains(id); }

  private:
    using Level = std::list<Order>;
    using Bids = std::map<Price, Level, std::greater<>>;
    using Asks = std::map<Price, Level, std::less<>>;

    struct Locator {
        Side side;
        Price price;
        Level::iterator it;
    };

    // Matches `taker` against the opposite side while prices cross (or always, for market).
    template <typename Book>
    void match(Order& taker, Book& book, bool is_market, std::vector<Trade>& trades);

    void rest(const Order& order);

    Bids bids_;
    Asks asks_;
    std::unordered_map<OrderId, Locator> index_;
};

}  // namespace ob
