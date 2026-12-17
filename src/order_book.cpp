#include "orderbook/order_book.hpp"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace ob {

namespace {

bool crosses(Side taker_side, Price taker_price, Price level_price) {
    return taker_side == Side::Buy ? level_price <= taker_price : level_price >= taker_price;
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// Copying
// ---------------------------------------------------------------------------------------------
OrderBook::OrderBook(const OrderBook& other)
    : bids_(other.bids_),
      asks_(other.asks_),
      nodes_(other.nodes_),
      free_head_(other.free_head_),
      index_(other.index_) {
    relink_levels();
}

OrderBook& OrderBook::operator=(const OrderBook& other) {
    if (this != &other) {
        OrderBook copy(other);
        *this = std::move(copy);
    }
    return *this;
}

void OrderBook::relink_levels() {
    auto relink = [&](auto& book) {
        for (auto& [price, level] : book) {
            for (std::uint32_t n = level.head; n != kNil; n = nodes_[n].next) {
                nodes_[n].level = &level;
            }
        }
    };
    relink(bids_);
    relink(asks_);
}

// ---------------------------------------------------------------------------------------------
// Pool, FIFO links and index
// ---------------------------------------------------------------------------------------------
void OrderBook::reserve_one() {
    index_.reserve_one();
    if (free_head_ == kNil && nodes_.size() == nodes_.capacity()) {
        if (nodes_.size() >= kNil) throw std::length_error("OrderBook: too many orders");
        nodes_.reserve(std::max<std::size_t>(16, nodes_.capacity() * 2));
    }
}

std::uint32_t OrderBook::alloc_node(const Order& order) {
    std::uint32_t n;
    if (free_head_ != kNil) {
        n = free_head_;
        free_head_ = nodes_[n].next;
    } else {
        n = static_cast<std::uint32_t>(nodes_.size());
        nodes_.emplace_back();  // capacity reserved by reserve_one(): no reallocation
    }
    Node& node = nodes_[n];
    node.order = order;
    node.prev = node.next = kNil;
    node.level = nullptr;
    return n;
}

void OrderBook::free_node(std::uint32_t n) {
    Node& node = nodes_[n];
    node.level = nullptr;
    node.prev = kNil;
    node.next = free_head_;
    free_head_ = n;
}

void OrderBook::link_back(Level& level, std::uint32_t n) {
    Node& node = nodes_[n];
    node.level = &level;
    node.prev = level.tail;
    node.next = kNil;
    if (level.tail != kNil) {
        nodes_[level.tail].next = n;
    } else {
        level.head = n;
    }
    level.tail = n;
    ++level.count;
}

void OrderBook::unlink(Level& level, std::uint32_t n) {
    Node& node = nodes_[n];
    if (node.prev != kNil) {
        nodes_[node.prev].next = node.next;
    } else {
        level.head = node.next;
    }
    if (node.next != kNil) {
        nodes_[node.next].prev = node.prev;
    } else {
        level.tail = node.prev;
    }
    node.prev = node.next = kNil;
    node.level = nullptr;
    --level.count;
}

template <typename Book>
void OrderBook::erase_level_if_empty(Book& book, Price price) {
    auto it = book.find(price);
    if (it != book.end() && it->second.count == 0) book.erase(it);
}

void OrderBook::erase(std::uint32_t n) {
    const Order order = nodes_[n].order;
    Level& level = *nodes_[n].level;
    index_.erase(order.id);
    unlink(level, n);
    free_node(n);
    if (level.count == 0) {
        if (order.side == Side::Buy) {
            erase_level_if_empty(bids_, order.price);
        } else {
            erase_level_if_empty(asks_, order.price);
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Live matching
// ---------------------------------------------------------------------------------------------
template <typename Book>
void OrderBook::match(Order& taker, Book& book, bool is_market, std::vector<Trade>& trades) {
    while (taker.quantity > 0 && !book.empty()) {
        auto level_it = book.begin();  // best price on the opposite side
        if (!is_market && !crosses(taker.side, taker.price, level_it->first)) break;

        Level& level = level_it->second;
        while (taker.quantity > 0 && level.head != kNil) {
            const std::uint32_t n = level.head;  // oldest order at this price = time priority
            Order& maker = nodes_[n].order;
            const Quantity fill = std::min(taker.quantity, maker.quantity);
            trades.push_back({maker.id, taker.id, maker.price, fill});
            taker.quantity -= fill;
            maker.quantity -= fill;
            if (maker.quantity == 0) {
                index_.erase(maker.id);
                unlink(level, n);
                free_node(n);
            }
        }
        if (level.count == 0) book.erase(level_it);
    }
}

void OrderBook::rest(const Order& order) {
    reserve_one();  // may throw; nothing has changed yet
    Level& level = order.side == Side::Buy ? bids_[order.price] : asks_[order.price];  // may throw
    const std::uint32_t n = alloc_node(order);
    link_back(level, n);
    index_.insert(order.id, n);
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
    const std::uint32_t n = index_.find(id);
    if (n == detail::FlatIndex::kNone) return false;
    erase(n);
    return true;
}

std::vector<Trade> OrderBook::modify(OrderId id, Price new_price, Quantity new_quantity) {
    const std::uint32_t n = index_.find(id);
    if (n == detail::FlatIndex::kNone) return {};  // unknown id: book unchanged

    // Validate before touching the book, using the same rule as add_limit (price > 0,
    // quantity > 0). Checking here, before cancel(), matters: otherwise the order would be
    // cancelled and then rejected by add_limit, silently deleting it.
    if (new_price <= 0 || new_quantity == 0) return {};

    Order& order = nodes_[n].order;
    if (new_price == order.price && new_quantity <= order.quantity) {
        // Same price, same or smaller size: edit the node in place. It stays where it is in
        // the FIFO, so the order keeps its time priority. No trades: the price did not move.
        order.quantity = new_quantity;
        return {};
    }

    // Price change or size increase: cancel + re-add, which loses time priority and may cross.
    // Copy the side before cancel(): it frees the node.
    const Side side = order.side;
    cancel(id);
    return add_limit(id, side, new_price, new_quantity);
}

// ---------------------------------------------------------------------------------------------
// Historical replay
// ---------------------------------------------------------------------------------------------
OrderBook::ReplayResult OrderBook::add_resting(OrderId id, Side side, Price price,
                                               Quantity quantity) {
    if (price <= 0) return ReplayResult::InvalidPrice;
    if (quantity == 0) return ReplayResult::ZeroQuantity;
    if (index_.contains(id)) return ReplayResult::DuplicateId;
    rest(Order{id, side, price, quantity});  // back of the queue: FIFO, never matches
    return ReplayResult::Ok;
}

OrderBook::ReplayResult OrderBook::reduce(OrderId id, Quantity quantity) {
    if (quantity == 0) return ReplayResult::ZeroQuantity;
    const std::uint32_t n = index_.find(id);
    if (n == detail::FlatIndex::kNone) return ReplayResult::UnknownId;

    Order& order = nodes_[n].order;
    if (quantity > order.quantity) return ReplayResult::QuantityTooLarge;
    if (quantity < order.quantity) {
        order.quantity -= quantity;  // edited in place: FIFO position (time priority) is kept
        return ReplayResult::Ok;
    }
    erase(n);  // also drops the level if this was its last order
    return ReplayResult::Removed;
}

OrderBook::ReplayResult OrderBook::replace(OrderId old_id, OrderId new_id, Price new_price,
                                           Quantity new_quantity) {
    if (new_price <= 0) return ReplayResult::InvalidPrice;
    if (new_quantity == 0) return ReplayResult::ZeroQuantity;
    const std::uint32_t n = index_.find(old_id);
    if (n == detail::FlatIndex::kNone) return ReplayResult::UnknownId;
    if (new_id != old_id && index_.contains(new_id)) return ReplayResult::DuplicateId;

    // Move the same pool node to the back of the new level: no allocation unless the new price
    // opens a level (try_emplace runs before anything changes, so a throw leaves the book as it
    // was). Then drop the old level if it is now empty.
    Order& order = nodes_[n].order;
    const Price old_price = order.price;
    auto move_node = [&](auto& book) {
        Level& to = book.try_emplace(new_price).first->second;  // may throw: nothing changed yet
        unlink(*nodes_[n].level, n);
        link_back(to, n);
        if (old_price != new_price) erase_level_if_empty(book, old_price);
    };
    if (order.side == Side::Buy) {
        move_node(bids_);
    } else {
        move_node(asks_);
    }
    order.id = new_id;
    order.price = new_price;
    order.quantity = new_quantity;

    if (new_id != old_id) {
        // Re-key: erase + insert keeps the table's size, so insert needs no new capacity.
        index_.erase(old_id);
        index_.insert(new_id, n);
    }
    return ReplayResult::Ok;
}

// ---------------------------------------------------------------------------------------------
// Queries
// ---------------------------------------------------------------------------------------------
const Order* OrderBook::find(OrderId id) const {
    const std::uint32_t n = index_.find(id);
    return n == detail::FlatIndex::kNone ? nullptr : &nodes_[n].order;
}

void OrderBook::depth(Side side, std::size_t levels, std::vector<LevelSummary>& out) const {
    out.clear();
    auto collect = [&](const auto& book) {
        for (auto it = book.begin(); it != book.end() && out.size() < levels; ++it) {
            LevelSummary s{it->first, 0, it->second.count};
            for (std::uint32_t n = it->second.head; n != kNil; n = nodes_[n].next) {
                s.quantity += nodes_[n].order.quantity;
            }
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
            sum.orders += level.count;
            for (std::uint32_t n = level.head; n != kNil; n = nodes_[n].next) {
                sum.quantity += nodes_[n].order.quantity;
            }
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
            if (level.count == 0 || level.head == kNil) {
                return fail("empty level at price " + std::to_string(price));
            }
            std::uint32_t prev = kNil;
            std::uint32_t walked = 0;
            for (std::uint32_t n = level.head; n != kNil; n = nodes_[n].next) {
                if (n >= nodes_.size()) return fail("level links outside the pool");
                if (++walked > level.count) {
                    return fail("level at price " + std::to_string(price) +
                                " has more orders than its count (or a cycle)");
                }
                const Node& node = nodes_[n];
                const Order& o = node.order;
                ++resting;
                const std::string where = "order " + std::to_string(o.id);
                if (node.prev != prev) return fail(where + ": broken prev link");
                if (node.level != &level) return fail(where + ": points at another level");
                if (o.quantity == 0) return fail(where + " has zero quantity");
                if (o.side != side) return fail(where + " is on the wrong side");
                if (o.price != price) return fail(where + " is in the wrong level");
                if (index_.find(o.id) != n) return fail(where + ": index points somewhere else");
                prev = n;
            }
            if (walked != level.count) {
                return fail("level at price " + std::to_string(price) + " count is wrong");
            }
            if (level.tail != prev) return fail("level at price " + std::to_string(price) +
                                                " has a wrong tail");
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
    // Every pool node is either resting or on the free list.
    std::size_t free_nodes = 0;
    for (std::uint32_t n = free_head_; n != kNil; n = nodes_[n].next) {
        if (n >= nodes_.size() || nodes_[n].level != nullptr || ++free_nodes > nodes_.size()) {
            return fail("free list is corrupt");
        }
    }
    if (resting + free_nodes != nodes_.size()) {
        return fail("pool has " + std::to_string(nodes_.size()) + " nodes but " +
                    std::to_string(resting) + " resting + " + std::to_string(free_nodes) +
                    " free");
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
    auto sum = [&](const auto& book) -> Quantity {
        auto it = book.find(price);
        if (it == book.end()) return 0;
        Quantity total = 0;
        for (std::uint32_t n = it->second.head; n != kNil; n = nodes_[n].next) {
            total += nodes_[n].order.quantity;
        }
        return total;
    };
    return side == Side::Buy ? sum(bids_) : sum(asks_);
}

}  // namespace ob
