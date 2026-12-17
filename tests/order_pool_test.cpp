// Stage 3, step 3: the pooled order book and its flat hash index.
//
// FlatIndex is checked against std::unordered_map under random inserts and erases (the
// backward-shift deletion is the part that is easy to get wrong). The book is checked against
// a deliberately naive reference model under a long random stream of replay operations: after
// every operation the invariants hold, and at checkpoints the full depth of both sides and the
// exact FIFO order of every level (observed by sweeping a copy with a market order) match.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <deque>
#include <map>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

#include "orderbook/detail/flat_index.hpp"
#include "orderbook/order_book.hpp"

using ob::OrderBook;
using ob::OrderId;
using ob::Price;
using ob::Quantity;
using ob::Side;
using Result = OrderBook::ReplayResult;

TEST(FlatIndex, MatchesUnorderedMapUnderRandomInsertsAndErases) {
    ob::detail::FlatIndex idx;
    std::unordered_map<OrderId, std::uint32_t> ref;
    std::mt19937_64 rng(42);
    for (int step = 0; step < 200'000; ++step) {
        // Small key space with clustered keys, so probe runs collide and wrap around.
        const OrderId key = rng() % 5'000 * (step % 3 == 0 ? 1 : 64);
        if (rng() % 3 != 0 && !ref.contains(key)) {
            idx.reserve_one();
            const auto v = static_cast<std::uint32_t>(rng() % 1'000'000);
            idx.insert(key, v);
            ref[key] = v;
        } else {
            EXPECT_EQ(idx.erase(key), ref.erase(key) == 1);
        }
        if (step % 10'000 == 0) {
            ASSERT_EQ(idx.size(), ref.size());
            for (const auto& [k, v] : ref) ASSERT_EQ(idx.find(k), v) << k;
        }
    }
    for (OrderId k = 0; k < 5'000 * 64; k += 7) {
        const auto it = ref.find(k);
        EXPECT_EQ(idx.find(k), it == ref.end() ? ob::detail::FlatIndex::kNone : it->second);
    }
}

TEST(FlatIndex, AssignAndClear) {
    ob::detail::FlatIndex idx;
    EXPECT_EQ(idx.find(1), ob::detail::FlatIndex::kNone);
    EXPECT_FALSE(idx.erase(1));
    idx.reserve_one();
    idx.insert(0, 5);  // id 0 is a valid key
    EXPECT_EQ(idx.find(0), 5u);
    EXPECT_TRUE(idx.assign(0, 9));
    EXPECT_EQ(idx.find(0), 9u);
    EXPECT_FALSE(idx.assign(1, 9));
    idx.clear();
    EXPECT_EQ(idx.size(), 0u);
    EXPECT_FALSE(idx.contains(0));
}

namespace {

// Naive reference: per side, price -> FIFO of ids; id -> (side, price, quantity).
struct Model {
    struct O {
        Side side;
        Price price;
        Quantity qty;
    };
    std::map<Price, std::deque<OrderId>, std::greater<>> bids;
    std::map<Price, std::deque<OrderId>> asks;
    std::unordered_map<OrderId, O> orders;

    template <typename F>
    void with_side(Side s, F&& f) {
        if (s == Side::Buy) {
            f(bids);
        } else {
            f(asks);
        }
    }
    void remove_from_level(OrderId id) {
        const O o = orders.at(id);
        with_side(o.side, [&](auto& book) {
            auto& q = book.at(o.price);
            q.erase(std::find(q.begin(), q.end(), id));
            if (q.empty()) book.erase(o.price);
        });
    }
    Result add(OrderId id, Side s, Price p, Quantity q) {
        if (p <= 0) return Result::InvalidPrice;
        if (q == 0) return Result::ZeroQuantity;
        if (orders.contains(id)) return Result::DuplicateId;
        orders[id] = {s, p, q};
        with_side(s, [&](auto& book) { book[p].push_back(id); });
        return Result::Ok;
    }
    Result reduce(OrderId id, Quantity q) {
        if (q == 0) return Result::ZeroQuantity;
        auto it = orders.find(id);
        if (it == orders.end()) return Result::UnknownId;
        if (q > it->second.qty) return Result::QuantityTooLarge;
        if (q < it->second.qty) {
            it->second.qty -= q;
            return Result::Ok;
        }
        remove_from_level(id);
        orders.erase(id);
        return Result::Removed;
    }
    bool cancel(OrderId id) {
        if (!orders.contains(id)) return false;
        remove_from_level(id);
        orders.erase(id);
        return true;
    }
    Result replace(OrderId old_id, OrderId new_id, Price p, Quantity q) {
        if (p <= 0) return Result::InvalidPrice;
        if (q == 0) return Result::ZeroQuantity;
        if (!orders.contains(old_id)) return Result::UnknownId;
        if (new_id != old_id && orders.contains(new_id)) return Result::DuplicateId;
        const Side s = orders.at(old_id).side;
        remove_from_level(old_id);
        orders.erase(old_id);
        orders[new_id] = {s, p, q};
        with_side(s, [&](auto& book) { book[p].push_back(new_id); });
        return Result::Ok;
    }
    // Every resting order on one side, best level first and FIFO within a level.
    std::vector<std::pair<OrderId, Quantity>> queue(Side s) {
        std::vector<std::pair<OrderId, Quantity>> out;
        with_side(s, [&](auto& book) {
            for (const auto& [p, q] : book) {
                for (const OrderId id : q) out.emplace_back(id, orders.at(id).qty);
            }
        });
        return out;
    }
};

// The book's queue on one side, read by sweeping a copy with a market order from the other
// side: trades come out in exactly price-time priority.
std::vector<std::pair<OrderId, Quantity>> sweep(const OrderBook& book, Side side) {
    OrderBook copy = book;  // also exercises the copy constructor
    const auto trades =
        copy.add_market(UINT64_MAX, side == Side::Buy ? Side::Sell : Side::Buy, UINT32_MAX);
    std::vector<std::pair<OrderId, Quantity>> out;
    for (const auto& t : trades) out.emplace_back(t.maker_id, t.quantity);
    return out;
}

}  // namespace

TEST(OrderPool, RandomReplayOperationsMatchAReferenceModel) {
    OrderBook book;
    Model model;
    std::mt19937_64 rng(20261217);
    std::vector<OrderId> live;
    OrderId next_id = 1;
    auto pick = [&]() -> OrderId {
        if (live.empty() || rng() % 20 == 0) return next_id + 1'000'000;  // unknown id
        return live[rng() % live.size()];
    };
    auto forget = [&](OrderId id) {
        auto it = std::find(live.begin(), live.end(), id);
        if (it != live.end()) {
            *it = live.back();
            live.pop_back();
        }
    };
    for (int step = 0; step < 60'000; ++step) {
        const auto op = rng() % 10;
        const Side side = rng() % 2 == 0 ? Side::Buy : Side::Sell;
        // Few distinct prices, so levels fill, empty and get reused all the time.
        const Price price = 1'000 + static_cast<Price>(rng() % 12) * (side == Side::Buy ? -1 : 1);
        const auto qty = static_cast<Quantity>(rng() % 50);  // sometimes 0: rejected
        if (op < 4) {
            const OrderId id = rng() % 25 == 0 && !live.empty() ? live.front() : next_id++;
            const Price p = rng() % 200 == 0 ? 0 : price;  // sometimes invalid
            const Result r = book.add_resting(id, side, p, qty);
            ASSERT_EQ(r, model.add(id, side, p, qty));
            if (r == Result::Ok) live.push_back(id);
        } else if (op < 7) {
            const OrderId id = pick();
            const Result r = book.reduce(id, qty);
            ASSERT_EQ(r, model.reduce(id, qty));
            if (r == Result::Removed) forget(id);
        } else if (op < 8) {
            const OrderId id = pick();
            ASSERT_EQ(book.cancel(id), model.cancel(id));
            forget(id);
        } else {
            const OrderId old_id = pick();
            OrderId new_id = next_id++;
            if (rng() % 4 == 0) new_id = old_id;                            // same ref
            if (rng() % 30 == 0 && !live.empty()) new_id = live.back();     // ref in use
            const Price p = model.orders.contains(old_id) && rng() % 3 == 0
                                ? model.orders.at(old_id).price  // same price: still loses priority
                                : price;
            const Result r = book.replace(old_id, new_id, p, qty);
            ASSERT_EQ(r, model.replace(old_id, new_id, p, qty)) << step;
            if (r == Result::Ok) {
                forget(old_id);
                live.push_back(new_id);
            }
        }
        std::string error;
        ASSERT_TRUE(book.check_invariants(&error)) << "step " << step << ": " << error;
        ASSERT_EQ(book.order_count(), model.orders.size());
        if (step % 2'000 == 0) {
            ASSERT_EQ(sweep(book, Side::Buy), model.queue(Side::Buy)) << step;
            ASSERT_EQ(sweep(book, Side::Sell), model.queue(Side::Sell)) << step;
        }
    }
    EXPECT_GT(book.order_count(), 0u);
}

TEST(OrderPool, CopiesAreIndependentAndConsistent) {
    OrderBook a;
    for (OrderId id = 1; id <= 100; ++id) {
        const bool buy = id % 2 == 1;
        const auto offset = static_cast<Price>(id % 5);
        ASSERT_EQ(a.add_resting(id, buy ? Side::Buy : Side::Sell, buy ? 100 - offset : 110 + offset, 10),
                  Result::Ok);
    }
    OrderBook b = a;
    ASSERT_TRUE(b.check_invariants());
    // Changing the copy must not touch the original, and vice versa.
    ASSERT_TRUE(b.cancel(1));
    ASSERT_EQ(b.replace(2, 500, 111, 7), Result::Ok);
    EXPECT_TRUE(a.contains(1));
    EXPECT_TRUE(a.contains(2));
    EXPECT_FALSE(a.contains(500));
    EXPECT_TRUE(a.check_invariants());
    EXPECT_TRUE(b.check_invariants());
    // Copy assignment and moves.
    OrderBook c;
    c = b;
    EXPECT_TRUE(c.check_invariants());
    EXPECT_EQ(c.order_count(), b.order_count());
    OrderBook d = std::move(c);
    EXPECT_TRUE(d.check_invariants());
    EXPECT_EQ(d.order_count(), b.order_count());
    ASSERT_EQ(d.reduce(3, 10), Result::Removed);
    EXPECT_TRUE(d.check_invariants());
}

TEST(OrderPool, FreedNodesAreReusedSoTheBookDoesNotGrow) {
    OrderBook book;
    for (int round = 0; round < 100; ++round) {
        for (OrderId i = 0; i < 1'000; ++i) {
            const OrderId id = static_cast<OrderId>(round) * 1'000 + i;
            ASSERT_EQ(book.add_resting(id, Side::Buy, 100 + static_cast<Price>(i % 10), 5),
                      Result::Ok);
        }
        for (OrderId i = 0; i < 1'000; ++i) {
            ASSERT_TRUE(book.cancel(static_cast<OrderId>(round) * 1'000 + i));
        }
        ASSERT_TRUE(book.check_invariants());
        ASSERT_EQ(book.order_count(), 0u);
        ASSERT_FALSE(book.best_bid());
    }
}
