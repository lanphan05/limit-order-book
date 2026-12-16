#include "orderbook/order_book.hpp"

#include <algorithm>
#include <iterator>
#include <utility>

namespace ob {

namespace {

bool crosses(Side taker_side, Price taker_price, Price level_price) {
    return taker_side == Side::Buy ? level_price <= taker_price : level_price >= taker_price;
}

}  // namespace

template <typename Book>
void OrderBook::match(Order& taker, Book& book, bool is_market, std::vector<Trade>& trades) {
    while (taker.quantity > 0 && !book.empty()) {
        auto level_it = book.begin();  // best price on the opposite side
        if (!is_market && !crosses(taker.side, taker.price, level_it->first)) break;

        Level& level = level_it->second;
        while (taker.quantity > 0 && !level.empty()) {
            Order& maker = level.front();  // oldest order at this price = time priority
            const Quantity fill = std::min(taker.quantity, maker.quantity);
            trades.push_back({maker.id, taker.id, maker.price, fill});
            taker.quantity -= fill;
            maker.quantity -= fill;
            if (maker.quantity == 0) {
                index_.erase(maker.id);
                level.pop_front();
            }
        }
        if (level.empty()) book.erase(level_it);
    }
}

void OrderBook::rest(const Order& order) {
    Level* level = order.side == Side::Buy ? &bids_[order.price] : &asks_[order.price];
    level->push_back(order);
    index_[order.id] = Locator{order.side, order.price, std::prev(level->end())};
}

std::vector<Trade> OrderBook::add_limit(OrderId id, Side side, Price price, Quantity quantity) {
    std::vector<Trade> trades;
    if (price <= 0 || quantity == 0 || index_.contains(id)) return trades;

    Order taker{id, side, price, quantity};
    if (side == Side::Buy) {
        match(taker, asks_, /*is_market=*/false, trades);
    } else {
        match(taker, bids_, /*is_market=*/false, trades);
    }
    if (taker.quantity > 0) rest(taker);
    return trades;
}

std::vector<Trade> OrderBook::add_market(OrderId id, Side side, Quantity quantity) {
    std::vector<Trade> trades;
    if (quantity == 0) return trades;

    Order taker{id, side, /*price=*/0, quantity};
    if (side == Side::Buy) {
        match(taker, asks_, /*is_market=*/true, trades);
    } else {
        match(taker, bids_, /*is_market=*/true, trades);
    }
    return trades;
}

bool OrderBook::cancel(OrderId id) {
    auto found = index_.find(id);
    if (found == index_.end()) return false;
    erase(found);
    return true;
}

void OrderBook::erase(Index::iterator found) {
    const Locator loc = found->second;
    index_.erase(found);

    auto erase_from = [&](auto& book) {
        auto level_it = book.find(loc.price);
        level_it->second.erase(loc.it);
        if (level_it->second.empty()) book.erase(level_it);
    };
    if (loc.side == Side::Buy) {
        erase_from(bids_);
    } else {
        erase_from(asks_);
    }
}

std::vector<Trade> OrderBook::modify(OrderId id, Price new_price, Quantity new_quantity) {
    auto found = index_.find(id);
    if (found == index_.end()) return {};  // unknown id: book unchanged

    // Validate before touching the book, using the same rule as add_limit (price > 0,
    // quantity > 0). Checking here, before cancel(), matters: otherwise the order would be
    // cancelled and then rejected by add_limit, silently deleting it.
    if (new_price <= 0 || new_quantity == 0) return {};

    Locator& loc = found->second;
    const Quantity current_quantity = loc.it->quantity;

    if (new_price == loc.price && new_quantity <= current_quantity) {
        // Same price, same or smaller size: edit the list node in place. The node stays where
        // it is in the FIFO, so the order keeps its time priority. No trades are possible
        // because the price did not move.
        loc.it->quantity = new_quantity;
        return {};
    }

    // Price change or size increase: cancel + re-add, which loses time priority and may cross.
    // Copy what we need *before* cancel(): cancel erases both the list node and the index
    // entry, so `loc` and `loc.it` dangle afterwards.
    const Side side = loc.side;
    cancel(id);
    return add_limit(id, side, new_price, new_quantity);
}

OrderBook::ReplayResult OrderBook::add_resting(OrderId id, Side side, Price price,
                                               Quantity quantity) {
    if (price <= 0) return ReplayResult::InvalidPrice;
    if (quantity == 0) return ReplayResult::ZeroQuantity;

    // One hash lookup: reserve the index slot, and fail on a duplicate before touching levels.
    auto [slot, inserted] = index_.try_emplace(id);
    if (!inserted) return ReplayResult::DuplicateId;

    try {
        Level& level = side == Side::Buy ? bids_[price] : asks_[price];
        level.push_back(Order{id, side, price, quantity});  // back of the queue: FIFO
        slot->second = Locator{side, price, std::prev(level.end())};
    } catch (...) {
        index_.erase(slot);  // allocation failed: do not leave a dangling index entry
        throw;
    }
    return ReplayResult::Ok;
}

OrderBook::ReplayResult OrderBook::reduce(OrderId id, Quantity quantity) {
    if (quantity == 0) return ReplayResult::ZeroQuantity;
    auto found = index_.find(id);
    if (found == index_.end()) return ReplayResult::UnknownId;

    Order& order = *found->second.it;
    if (quantity > order.quantity) return ReplayResult::QuantityTooLarge;
    if (quantity < order.quantity) {
        order.quantity -= quantity;  // edited in place: FIFO position (time priority) is kept
        return ReplayResult::Ok;
    }
    erase(found);  // also drops the level if this was its last order
    return ReplayResult::Removed;
}

OrderBook::ReplayResult OrderBook::replace(OrderId old_id, OrderId new_id, Price new_price,
                                           Quantity new_quantity) {
    if (new_price <= 0) return ReplayResult::InvalidPrice;
    if (new_quantity == 0) return ReplayResult::ZeroQuantity;
    auto found = index_.find(old_id);
    if (found == index_.end()) return ReplayResult::UnknownId;
    if (new_id != old_id && index_.contains(new_id)) return ReplayResult::DuplicateId;

    Locator& loc = found->second;
    // Move the existing list node to the back of the new level with splice: no allocation, no
    // copy, and the iterator stays valid. Then drop the old level if it is now empty.
    auto move_node = [&](auto& book) {
        auto from = book.find(loc.price);
        auto to = book.try_emplace(new_price).first;  // allocates only for a brand-new level
        to->second.splice(to->second.end(), from->second, loc.it);
        if (from->second.empty()) book.erase(from);  // never `to`: it just received the node
    };
    if (loc.side == Side::Buy) {
        move_node(bids_);
    } else {
        move_node(asks_);
    }
    loc.it->id = new_id;
    loc.it->price = new_price;
    loc.it->quantity = new_quantity;
    loc.price = new_price;

    if (new_id != old_id) {
        // Re-key the index entry in place: extract() keeps the node, so no allocation either.
        auto node = index_.extract(found);
        node.key() = new_id;
        index_.insert(std::move(node));
    }
    return ReplayResult::Ok;
}

const Order* OrderBook::find(OrderId id) const {
    auto found = index_.find(id);
    return found == index_.end() ? nullptr : &*found->second.it;
}

void OrderBook::depth(Side side, std::size_t levels, std::vector<LevelSummary>& out) const {
    out.clear();
    auto collect = [&](const auto& book) {
        for (auto it = book.begin(); it != book.end() && out.size() < levels; ++it) {
            LevelSummary s{it->first, 0, it->second.size()};
            for (const Order& o : it->second) s.quantity += o.quantity;
            out.push_back(s);
        }
    };
    if (side == Side::Buy) {
        collect(bids_);
    } else {
        collect(asks_);
    }
}

std::vector<OrderBook::LevelSummary> OrderBook::depth(Side side, std::size_t levels) const {
    std::vector<LevelSummary> out;
    depth(side, levels, out);
    return out;
}

OrderBook::SideSummary OrderBook::side_summary(Side side) const {
    SideSummary sum;
    auto collect = [&](const auto& book) {
        sum.levels = book.size();
        for (const auto& [price, level] : book) {
            sum.orders += level.size();
            for (const Order& o : level) sum.quantity += o.quantity;
        }
    };
    if (side == Side::Buy) {
        collect(bids_);
    } else {
        collect(asks_);
    }
    return sum;
}

bool OrderBook::check_invariants(std::string* error) const {
    auto fail = [error](std::string msg) {
        if (error != nullptr) *error = std::move(msg);
        return false;
    };

    std::size_t resting = 0;
    auto check_side = [&](const auto& book, Side side) -> bool {
        for (const auto& [price, level] : book) {
            if (level.empty()) return fail("empty level at price " + std::to_string(price));
            for (auto it = level.begin(); it != level.end(); ++it) {
                ++resting;
                const std::string where = "order " + std::to_string(it->id);
                if (it->quantity == 0) return fail(where + " has zero quantity");
                if (it->side != side) return fail(where + " is on the wrong side");
                if (it->price != price) return fail(where + " is in the wrong level");
                const auto idx = index_.find(it->id);
                if (idx == index_.end()) return fail(where + " is not indexed");
                const Locator& loc = idx->second;
                if (loc.side != side || loc.price != price || &*loc.it != &*it) {
                    return fail(where + ": index points somewhere else");
                }
            }
        }
        return true;
    };
    if (!check_side(bids_, Side::Buy) || !check_side(asks_, Side::Sell)) return false;
    // Every resting order is indexed and points back at itself, so equal counts mean the index
    // has no extra (stale) entries.
    if (resting != index_.size()) {
        return fail("index has " + std::to_string(index_.size()) + " entries but " +
                    std::to_string(resting) + " orders are resting");
    }
    return true;
}

std::optional<Price> OrderBook::best_bid() const {
    if (bids_.empty()) return std::nullopt;
    return bids_.begin()->first;
}

std::optional<Price> OrderBook::best_ask() const {
    if (asks_.empty()) return std::nullopt;
    return asks_.begin()->first;
}

Quantity OrderBook::volume_at(Side side, Price price) const {
    auto sum = [price](const auto& book) -> Quantity {
        auto it = book.find(price);
        if (it == book.end()) return 0;
        Quantity total = 0;
        for (const Order& o : it->second) total += o.quantity;
        return total;
    };
    return side == Side::Buy ? sum(bids_) : sum(asks_);
}

}  // namespace ob
