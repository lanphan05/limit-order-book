#include "orderbook/order_book.hpp"

#include <algorithm>
#include <iterator>
#include <stdexcept>
#include <utility>

namespace ob {

namespace {

bool crosses(Side taker_side, Price taker_price, Price level_price) {
    return taker_side == Side::Buy ? level_price <= taker_price : level_price >= taker_price;
}

// Ladder order: bids ascending, asks descending, so the best price is at the back.
bool sorts_before(Side side, Price a, Price b) {
    return side == Side::Buy ? a < b : a > b;
}

// First position in `l` whose price does not sort before `price` (lower_bound). Activity
// clusters at the best price, which is at the back, so look at the last few entries first and
// fall back to a binary search over the rest.
template <typename Ladder, typename Price_>
auto ladder_position(Ladder& l, Side side, Price_ price) {
    constexpr std::size_t kScan = 8;
    auto it = l.end();
    for (std::size_t i = 0; i < kScan && it != l.begin(); ++i) {
        auto prev = std::prev(it);
        if (!sorts_before(side, price, prev->price)) {  // prev->price <= price in ladder order
            return prev->price == price ? prev : it;
        }
        it = prev;
    }
    return std::lower_bound(l.begin(), it, price, [side](const auto& r, Price_ p) {
        return sorts_before(side, r.price, p);
    });
}

template <typename Vector>
void grow_for_one(Vector& v, std::size_t limit) {
    if (v.size() < v.capacity()) return;
    if (v.size() >= limit) throw std::length_error("OrderBook: too many orders or levels");
    v.reserve(std::max<std::size_t>(8, v.capacity() * 2));
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// Pools, FIFO links, ladders and index
// ---------------------------------------------------------------------------------------------
void OrderBook::reserve_one(Side side) {
    index_.reserve_one();
    if (free_head_ == kNil) grow_for_one(nodes_, kNil);
    if (free_level_ == kNil) grow_for_one(levels_, kNil);
    grow_for_one(ladder(side), kNil);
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
    node.level = kNil;
    return n;
}

void OrderBook::free_node(std::uint32_t n) {
    Node& node = nodes_[n];
    node.level = kNil;
    node.prev = kNil;
    node.next = free_head_;
    free_head_ = n;
}

void OrderBook::link_back(std::uint32_t lv, std::uint32_t n) {
    Level& level = levels_[lv];
    Node& node = nodes_[n];
    node.level = lv;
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

void OrderBook::unlink(std::uint32_t lv, std::uint32_t n) {
    Level& level = levels_[lv];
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
    node.level = kNil;
    --level.count;
}

std::uint32_t OrderBook::find_level(Side side, Price price) const {
    const Ladder& l = ladder(side);
    auto it = ladder_position(l, side, price);
    return it != l.end() && it->price == price ? it->level : kNil;
}

std::uint32_t OrderBook::level_at(Side side, Price price) {
    Ladder& l = ladder(side);
    auto it = ladder_position(l, side, price);
    if (it != l.end() && it->price == price) return it->level;

    std::uint32_t lv;
    if (free_level_ != kNil) {
        lv = free_level_;
        free_level_ = levels_[lv].head;
    } else {
        lv = static_cast<std::uint32_t>(levels_.size());
        levels_.emplace_back();  // capacity reserved by reserve_one(): no reallocation
    }
    levels_[lv] = Level{price, kNil, kNil, 0};
    l.insert(it, LevelRef{price, lv});  // capacity reserved: shifts only the better levels
    return lv;
}

void OrderBook::drop_level_if_empty(Side side, std::uint32_t lv) {
    Level& level = levels_[lv];
    if (level.count != 0) return;
    Ladder& l = ladder(side);
    if (!l.empty() && l.back().level == lv) {
        l.pop_back();  // the common case: the best level emptied
    } else {
        l.erase(ladder_position(l, side, level.price));
    }
    level.head = free_level_;
    level.tail = kNil;
    free_level_ = lv;
}

void OrderBook::erase(std::uint32_t n) {
    const std::uint32_t lv = nodes_[n].level;
    const Order order = nodes_[n].order;
    index_.erase(order.id);
    unlink(lv, n);
    free_node(n);
    drop_level_if_empty(order.side, lv);
}

// ---------------------------------------------------------------------------------------------
// Live matching
// ---------------------------------------------------------------------------------------------
void OrderBook::match(Order& taker, Side book_side, bool is_market, std::vector<Trade>& trades) {
    Ladder& book = ladder(book_side);
    while (taker.quantity > 0 && !book.empty()) {
        const LevelRef best = book.back();  // best price on the opposite side
        if (!is_market && !crosses(taker.side, taker.price, best.price)) break;

        while (taker.quantity > 0 && levels_[best.level].head != kNil) {
            const std::uint32_t n = levels_[best.level].head;  // oldest order = time priority
            Order& maker = nodes_[n].order;
            const Quantity fill = std::min(taker.quantity, maker.quantity);
            trades.push_back({maker.id, taker.id, maker.price, fill});
            taker.quantity -= fill;
            maker.quantity -= fill;
            if (maker.quantity == 0) {
                index_.erase(maker.id);
                unlink(best.level, n);
                free_node(n);
            }
        }
        drop_level_if_empty(book_side, best.level);
    }
}

void OrderBook::rest(const Order& order) {
    reserve_one(order.side);  // may throw; nothing has changed yet
    const std::uint32_t lv = level_at(order.side, order.price);
    const std::uint32_t n = alloc_node(order);
    link_back(lv, n);
    index_.insert(order.id, n);
}

std::vector<Trade> OrderBook::add_limit(OrderId id, Side side, Price price, Quantity quantity) {
    std::vector<Trade> trades;
    if (price <= 0 || quantity == 0 || index_.contains(id)) return trades;

    Order taker{id, side, price, quantity};
    match(taker, side == Side::Buy ? Side::Sell : Side::Buy, /*is_market=*/false, trades);
    if (taker.quantity > 0) rest(taker);
    return trades;
}

std::vector<Trade> OrderBook::add_market(OrderId id, Side side, Quantity quantity) {
    std::vector<Trade> trades;
    if (quantity == 0) return trades;

    Order taker{id, side, /*price=*/0, quantity};
    match(taker, side == Side::Buy ? Side::Sell : Side::Buy, /*is_market=*/true, trades);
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
    // opens a level, and that room is reserved before anything changes, so a throw leaves the
    // book as it was. Then drop the old level if it is now empty.
    const Side side = nodes_[n].order.side;
    reserve_one(side);  // may throw; nothing has changed yet
    const std::uint32_t from = nodes_[n].level;
    const std::uint32_t to = level_at(side, new_price);
    unlink(from, n);
    link_back(to, n);
    if (from != to) drop_level_if_empty(side, from);

    Order& order = nodes_[n].order;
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
    const Ladder& l = ladder(side);
    for (auto it = l.rbegin(); it != l.rend() && out.size() < levels; ++it) {
        const Level& level = levels_[it->level];
        LevelSummary s{it->price, 0, level.count};
        for (std::uint32_t n = level.head; n != kNil; n = nodes_[n].next) {
            s.quantity += nodes_[n].order.quantity;
        }
        out.push_back(s);
    }
}

std::vector<OrderBook::LevelSummary> OrderBook::depth(Side side, std::size_t levels) const {
    std::vector<LevelSummary> out;
    depth(side, levels, out);
    return out;
}

OrderBook::SideSummary OrderBook::side_summary(Side side) const {
    SideSummary sum;
    const Ladder& l = ladder(side);
    sum.levels = l.size();
    for (const LevelRef& ref : l) {
        const Level& level = levels_[ref.level];
        sum.orders += level.count;
        for (std::uint32_t n = level.head; n != kNil; n = nodes_[n].next) {
            sum.quantity += nodes_[n].order.quantity;
        }
    }
    return sum;
}

bool OrderBook::check_invariants(std::string* error) const {
    auto fail = [error](std::string msg) {
        if (error != nullptr) *error = std::move(msg);
        return false;
    };

    std::size_t resting = 0;
    std::size_t live_levels = 0;
    // The messages are built only on failure, so a passing check allocates nothing (it runs
    // over every resting order at the end of each replay).
    auto level_fail = [&](Price price, const char* what) {
        return fail("level at price " + std::to_string(price) + what);
    };
    auto order_fail = [&](OrderId id, const char* what) {
        return fail("order " + std::to_string(id) + what);
    };
    auto check_side = [&](Side side) -> bool {
        const Ladder& l = ladder(side);
        for (std::size_t i = 0; i < l.size(); ++i) {
            const LevelRef& ref = l[i];
            if (i > 0 && !sorts_before(side, l[i - 1].price, ref.price)) {
                return level_fail(ref.price, ": price ladder out of order");
            }
            if (ref.level >= levels_.size()) {
                return level_fail(ref.price, ": refers outside the level pool");
            }
            const Level& level = levels_[ref.level];
            if (level.price != ref.price) return level_fail(ref.price, ": level holds another price");
            if (level.count == 0 || level.head == kNil) return level_fail(ref.price, " is empty");
            ++live_levels;
            std::uint32_t prev = kNil;
            std::uint32_t walked = 0;
            for (std::uint32_t n = level.head; n != kNil; n = nodes_[n].next) {
                if (n >= nodes_.size()) return level_fail(ref.price, ": links outside the pool");
                if (++walked > level.count) {
                    return level_fail(ref.price, ": more orders than its count");
                }
                const Node& node = nodes_[n];
                const Order& o = node.order;
                ++resting;
                if (node.prev != prev) return order_fail(o.id, ": broken prev link");
                if (node.level != ref.level) return order_fail(o.id, ": points at another level");
                if (o.quantity == 0) return order_fail(o.id, " has zero quantity");
                if (o.side != side) return order_fail(o.id, " is on the wrong side");
                if (o.price != ref.price) return order_fail(o.id, " is in the wrong level");
                if (index_.find(o.id) != n) {
                    return order_fail(o.id, ": index points somewhere else");
                }
                prev = n;
            }
            if (walked != level.count) return level_fail(ref.price, ": count is wrong");
            if (level.tail != prev) return level_fail(ref.price, ": wrong tail");
        }
        return true;
    };
    if (!check_side(Side::Buy) || !check_side(Side::Sell)) return false;
    // Every resting order is indexed and points back at itself, so equal counts mean the index
    // has no extra (stale) entries.
    if (resting != index_.size()) {
        return fail("index has " + std::to_string(index_.size()) + " entries but " +
                    std::to_string(resting) + " orders are resting");
    }
    // Every pool node and every level is either in use or on its free list.
    std::size_t free_nodes = 0;
    for (std::uint32_t n = free_head_; n != kNil; n = nodes_[n].next) {
        if (n >= nodes_.size() || nodes_[n].level != kNil || ++free_nodes > nodes_.size()) {
            return fail("free node list is corrupt");
        }
    }
    if (resting + free_nodes != nodes_.size()) {
        return fail("pool has " + std::to_string(nodes_.size()) + " nodes but " +
                    std::to_string(resting) + " resting + " + std::to_string(free_nodes) +
                    " free");
    }
    std::size_t free_levels = 0;
    for (std::uint32_t lv = free_level_; lv != kNil; lv = levels_[lv].head) {
        if (lv >= levels_.size() || levels_[lv].count != 0 || ++free_levels > levels_.size()) {
            return fail("free level list is corrupt");
        }
    }
    if (live_levels + free_levels != levels_.size()) {
        return fail("level pool has " + std::to_string(levels_.size()) + " levels but " +
                    std::to_string(live_levels) + " in use + " + std::to_string(free_levels) +
                    " free");
    }
    return true;
}

std::optional<Price> OrderBook::best_bid() const {
    if (bids_.empty()) return std::nullopt;
    return bids_.back().price;
}

std::optional<Price> OrderBook::best_ask() const {
    if (asks_.empty()) return std::nullopt;
    return asks_.back().price;
}

Quantity OrderBook::volume_at(Side side, Price price) const {
    const std::uint32_t lv = find_level(side, price);
    if (lv == kNil) return 0;
    Quantity total = 0;
    for (std::uint32_t n = levels_[lv].head; n != kNil; n = nodes_[n].next) {
        total += nodes_[n].order.quantity;
    }
    return total;
}

}  // namespace ob
