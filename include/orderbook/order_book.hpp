#pragma once

#include <functional>
#include <list>
#include <map>
#include <optional>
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
    // Returns the trades it produced. Duplicate ids and zero quantity are rejected (no trades).
    std::vector<Trade> add_limit(OrderId id, Side side, Price price, Quantity quantity);

    // Market order: matches against the opposite side until filled or the book is empty.
    // Any unfilled remainder is discarded (never rests).
    std::vector<Trade> add_market(OrderId id, Side side, Quantity quantity);

    // Removes a resting order. Returns false if the id is unknown.
    bool cancel(OrderId id);

    // Changes a resting order's quantity and/or price. Returns false if the id is unknown.
    // TODO(week 1): decide and document the priority rules, then make the tests pass:
    //   - quantity decrease at the same price keeps time priority (ITCH/NASDAQ behaviour)
    //   - price change or quantity increase loses priority (cancel + re-add)
    std::vector<Trade> modify(OrderId id, Price new_price, Quantity new_quantity);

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
