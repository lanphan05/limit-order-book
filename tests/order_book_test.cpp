#include "orderbook/order_book.hpp"

#include <string>

#include <gtest/gtest.h>

using ob::OrderBook;
using ob::Side;

TEST(OrderBook, EmptyBookHasNoTopOfBook) {
    OrderBook book;
    EXPECT_FALSE(book.best_bid().has_value());
    EXPECT_FALSE(book.best_ask().has_value());
    EXPECT_EQ(book.order_count(), 0u);
}

TEST(OrderBook, NonCrossingOrdersRest) {
    OrderBook book;
    EXPECT_TRUE(book.add_limit(1, Side::Buy, 100, 10).empty());
    EXPECT_TRUE(book.add_limit(2, Side::Sell, 101, 5).empty());
    EXPECT_EQ(book.best_bid(), 100);
    EXPECT_EQ(book.best_ask(), 101);
    EXPECT_EQ(book.volume_at(Side::Buy, 100), 10u);
}

TEST(OrderBook, BestPriceIsHighestBidAndLowestAsk) {
    OrderBook book;
    book.add_limit(1, Side::Buy, 99, 1);
    book.add_limit(2, Side::Buy, 100, 1);
    book.add_limit(3, Side::Sell, 103, 1);
    book.add_limit(4, Side::Sell, 102, 1);
    EXPECT_EQ(book.best_bid(), 100);
    EXPECT_EQ(book.best_ask(), 102);
}

TEST(OrderBook, PriceTimePriorityAtSameLevel) {
    OrderBook book;
    book.add_limit(1, Side::Sell, 100, 5);
    book.add_limit(2, Side::Sell, 100, 5);
    auto trades = book.add_limit(3, Side::Buy, 100, 5);
    ASSERT_EQ(trades.size(), 1u);
    EXPECT_EQ(trades[0].maker_id, 1u);  // first in, first filled
    EXPECT_TRUE(book.contains(2));
    EXPECT_FALSE(book.contains(1));
}

TEST(OrderBook, TradesAtRestingPrice) {
    OrderBook book;
    book.add_limit(1, Side::Sell, 100, 5);
    auto trades = book.add_limit(2, Side::Buy, 105, 5);
    ASSERT_EQ(trades.size(), 1u);
    EXPECT_EQ(trades[0].price, 100);  // price improvement goes to the taker
}

TEST(OrderBook, PartialFillLeavesMakerRemainder) {
    OrderBook book;
    book.add_limit(1, Side::Sell, 100, 10);
    auto trades = book.add_limit(2, Side::Buy, 100, 4);
    ASSERT_EQ(trades.size(), 1u);
    EXPECT_EQ(trades[0].quantity, 4u);
    EXPECT_EQ(book.volume_at(Side::Sell, 100), 6u);
    EXPECT_FALSE(book.contains(2));
}

TEST(OrderBook, PartialFillRestsTakerRemainder) {
    OrderBook book;
    book.add_limit(1, Side::Sell, 100, 3);
    book.add_limit(2, Side::Buy, 100, 10);
    EXPECT_EQ(book.best_ask(), std::nullopt);
    EXPECT_EQ(book.best_bid(), 100);
    EXPECT_EQ(book.volume_at(Side::Buy, 100), 7u);
}

TEST(OrderBook, SweepsMultipleLevelsInPriceOrder) {
    OrderBook book;
    book.add_limit(1, Side::Sell, 102, 5);
    book.add_limit(2, Side::Sell, 100, 5);
    book.add_limit(3, Side::Sell, 101, 5);
    auto trades = book.add_limit(4, Side::Buy, 101, 12);
    ASSERT_EQ(trades.size(), 2u);
    EXPECT_EQ(trades[0].price, 100);
    EXPECT_EQ(trades[1].price, 101);
    EXPECT_EQ(book.best_bid(), 101);  // 2 left over, rests at its limit
    EXPECT_EQ(book.volume_at(Side::Buy, 101), 2u);
    EXPECT_EQ(book.best_ask(), 102);  // limit stopped the sweep
}

TEST(OrderBook, MarketOrderNeverRests) {
    OrderBook book;
    book.add_limit(1, Side::Buy, 100, 5);
    auto trades = book.add_market(2, Side::Sell, 8);
    ASSERT_EQ(trades.size(), 1u);
    EXPECT_EQ(trades[0].quantity, 5u);
    EXPECT_EQ(book.order_count(), 0u);
    EXPECT_FALSE(book.best_ask().has_value());
}

TEST(OrderBook, CancelRemovesOrderAndEmptyLevel) {
    OrderBook book;
    book.add_limit(1, Side::Buy, 100, 5);
    book.add_limit(2, Side::Buy, 99, 5);
    EXPECT_TRUE(book.cancel(1));
    EXPECT_EQ(book.best_bid(), 99);
    EXPECT_FALSE(book.contains(1));
}

TEST(OrderBook, CancelUnknownOrderReturnsFalse) {
    OrderBook book;
    EXPECT_FALSE(book.cancel(42));
    book.add_limit(1, Side::Buy, 100, 5);
    book.add_market(2, Side::Sell, 5);  // fully fills order 1
    EXPECT_FALSE(book.cancel(1));
}

TEST(OrderBook, RejectsNonPositivePrice) {
    OrderBook book;
    EXPECT_TRUE(book.add_limit(1, Side::Buy, 0, 5).empty());
    EXPECT_TRUE(book.add_limit(2, Side::Sell, -1, 5).empty());
    EXPECT_EQ(book.order_count(), 0u);
}

TEST(OrderBook, RejectsDuplicateIdAndZeroQuantity) {
    OrderBook book;
    book.add_limit(1, Side::Buy, 100, 5);
    book.add_limit(1, Side::Buy, 101, 5);
    book.add_limit(2, Side::Buy, 101, 0);
    EXPECT_EQ(book.order_count(), 1u);
    EXPECT_EQ(book.best_bid(), 100);
}

// ---------------------------------------------------------------------------
// OrderBook::modify
// ---------------------------------------------------------------------------

TEST(OrderBookModify, QuantityDecreaseKeepsPriority) {
    OrderBook book;
    book.add_limit(1, Side::Sell, 100, 10);
    book.add_limit(2, Side::Sell, 100, 10);
    book.modify(1, 100, 4);
    EXPECT_EQ(book.volume_at(Side::Sell, 100), 14u);
    auto trades = book.add_limit(3, Side::Buy, 100, 4);
    ASSERT_EQ(trades.size(), 1u);
    EXPECT_EQ(trades[0].maker_id, 1u);
}

TEST(OrderBookModify, QuantityIncreaseLosesPriority) {
    OrderBook book;
    book.add_limit(1, Side::Sell, 100, 5);
    book.add_limit(2, Side::Sell, 100, 5);
    book.modify(1, 100, 8);
    auto trades = book.add_limit(3, Side::Buy, 100, 5);
    ASSERT_EQ(trades.size(), 1u);
    EXPECT_EQ(trades[0].maker_id, 2u);
}

TEST(OrderBookModify, PriceChangeCanCross) {
    OrderBook book;
    book.add_limit(1, Side::Sell, 101, 5);
    book.add_limit(2, Side::Buy, 99, 5);
    auto trades = book.modify(2, 101, 5);
    ASSERT_EQ(trades.size(), 1u);
    EXPECT_EQ(trades[0].maker_id, 1u);
    EXPECT_EQ(book.order_count(), 0u);
}

TEST(OrderBookModify, UnknownIdDoesNothing) {
    OrderBook book;
    EXPECT_TRUE(book.modify(7, 100, 5).empty());
    EXPECT_EQ(book.order_count(), 0u);
}

// Shrinking the middle order of a three-order level must not move it: fills still go 1, 2, 3.
TEST(OrderBookModify, SamePriceDecreaseRetainsFifoPosition) {
    OrderBook book;
    book.add_limit(1, Side::Buy, 100, 5);
    book.add_limit(2, Side::Buy, 100, 5);
    book.add_limit(3, Side::Buy, 100, 5);

    EXPECT_TRUE(book.modify(2, 100, 2).empty());
    EXPECT_EQ(book.volume_at(Side::Buy, 100), 12u);
    EXPECT_EQ(book.order_count(), 3u);

    auto trades = book.add_market(4, Side::Sell, 12);
    ASSERT_EQ(trades.size(), 3u);
    EXPECT_EQ(trades[0].maker_id, 1u);
    EXPECT_EQ(trades[0].quantity, 5u);
    EXPECT_EQ(trades[1].maker_id, 2u);  // still second, with the reduced size
    EXPECT_EQ(trades[1].quantity, 2u);
    EXPECT_EQ(trades[2].maker_id, 3u);
    EXPECT_EQ(trades[2].quantity, 5u);
}

// Repricing a resting sell through the best bid makes it a taker: it trades at the bid's
// price, and the remainder rests at the new price under the same id.
TEST(OrderBookModify, PriceChangeProducesTrades) {
    OrderBook book;
    book.add_limit(1, Side::Buy, 100, 4);
    book.add_limit(2, Side::Sell, 105, 10);
    EXPECT_EQ(book.best_ask(), 105);

    auto trades = book.modify(2, 99, 10);
    ASSERT_EQ(trades.size(), 1u);
    EXPECT_EQ(trades[0].maker_id, 1u);
    EXPECT_EQ(trades[0].taker_id, 2u);
    EXPECT_EQ(trades[0].price, 100);  // resting order's price
    EXPECT_EQ(trades[0].quantity, 4u);

    EXPECT_FALSE(book.contains(1));
    EXPECT_TRUE(book.contains(2));
    EXPECT_EQ(book.best_bid(), std::nullopt);
    EXPECT_EQ(book.best_ask(), 99);
    EXPECT_EQ(book.volume_at(Side::Sell, 99), 6u);
    EXPECT_EQ(book.volume_at(Side::Sell, 105), 0u);
}

// Invalid modifies must leave the order exactly where it was (not cancelled, same priority).
TEST(OrderBookModify, InvalidPriceOrZeroQuantityLeavesBookUnchanged) {
    OrderBook book;
    book.add_limit(1, Side::Sell, 100, 5);
    book.add_limit(2, Side::Sell, 100, 5);

    EXPECT_TRUE(book.modify(1, 0, 5).empty());
    EXPECT_TRUE(book.modify(1, -10, 5).empty());
    EXPECT_TRUE(book.modify(1, 100, 0).empty());

    EXPECT_EQ(book.order_count(), 2u);
    EXPECT_EQ(book.volume_at(Side::Sell, 100), 10u);
    auto trades = book.add_limit(3, Side::Buy, 100, 5);
    ASSERT_EQ(trades.size(), 1u);
    EXPECT_EQ(trades[0].maker_id, 1u);  // order 1 kept its place at the front
}

// A price change is a replacement: moved to a level that already has an order, it queues
// behind that order, and moving back does not restore its original priority either.
TEST(OrderBookModify, PriceChangeReplacementLosesPriority) {
    OrderBook book;
    book.add_limit(1, Side::Buy, 100, 5);
    book.add_limit(2, Side::Buy, 100, 5);
    book.add_limit(3, Side::Buy, 99, 5);

    EXPECT_TRUE(book.modify(1, 99, 5).empty());  // 1 now queues behind 3 at 99
    EXPECT_EQ(book.volume_at(Side::Buy, 100), 5u);
    EXPECT_EQ(book.volume_at(Side::Buy, 99), 10u);
    EXPECT_TRUE(book.modify(1, 100, 5).empty());  // back to 100, now behind 2

    auto trades = book.add_market(4, Side::Sell, 10);
    ASSERT_EQ(trades.size(), 2u);
    EXPECT_EQ(trades[0].maker_id, 2u);
    EXPECT_EQ(trades[1].maker_id, 1u);
    EXPECT_TRUE(book.contains(3));
    EXPECT_EQ(book.order_count(), 1u);
}

// Same price and same quantity changes nothing: no trades and the order keeps its place.
TEST(OrderBookModify, SamePriceSameQuantityIsNoOp) {
    OrderBook book;
    book.add_limit(1, Side::Sell, 100, 5);
    book.add_limit(2, Side::Sell, 100, 5);

    EXPECT_TRUE(book.modify(1, 100, 5).empty());
    EXPECT_EQ(book.order_count(), 2u);
    EXPECT_EQ(book.volume_at(Side::Sell, 100), 10u);

    auto trades = book.add_limit(3, Side::Buy, 100, 5);
    ASSERT_EQ(trades.size(), 1u);
    EXPECT_EQ(trades[0].maker_id, 1u);
}

// ---------------------------------------------------------------------------
// Edge cases: empty book
// ---------------------------------------------------------------------------

// A market order with nothing to trade against produces no trades and never rests,
// on either side.
TEST(OrderBookEdge, MarketOrderOnEmptyBookDoesNothing) {
    OrderBook book;
    EXPECT_TRUE(book.add_market(1, Side::Buy, 10).empty());
    EXPECT_TRUE(book.add_market(2, Side::Sell, 10).empty());
    EXPECT_EQ(book.order_count(), 0u);
    EXPECT_FALSE(book.contains(1));
    EXPECT_FALSE(book.contains(2));
    EXPECT_FALSE(book.best_bid().has_value());
    EXPECT_FALSE(book.best_ask().has_value());
}

// Queries and cancels on an empty book are safe and report "nothing there".
TEST(OrderBookEdge, QueriesOnEmptyBookAreSafe) {
    OrderBook book;
    EXPECT_EQ(book.volume_at(Side::Buy, 100), 0u);
    EXPECT_EQ(book.volume_at(Side::Sell, 100), 0u);
    EXPECT_FALSE(book.cancel(1));
    EXPECT_TRUE(book.modify(1, 100, 5).empty());
    EXPECT_EQ(book.order_count(), 0u);
}

// A market order only trades against the opposite side: a resting bid does not stop a
// market buy from finding an empty ask side.
TEST(OrderBookEdge, MarketOrderIgnoresOwnSide) {
    OrderBook book;
    book.add_limit(1, Side::Buy, 100, 5);
    EXPECT_TRUE(book.add_market(2, Side::Buy, 5).empty());
    EXPECT_EQ(book.volume_at(Side::Buy, 100), 5u);
    EXPECT_EQ(book.order_count(), 1u);
}

// After a book is traded down to empty, every level is gone (no empty levels left behind
// to fool best_bid/best_ask), and the book works normally when orders arrive again.
TEST(OrderBookEdge, BookDrainedToEmptyThenReused) {
    OrderBook book;
    book.add_limit(1, Side::Sell, 100, 5);
    book.add_limit(2, Side::Sell, 101, 5);
    auto trades = book.add_market(3, Side::Buy, 10);
    ASSERT_EQ(trades.size(), 2u);
    EXPECT_EQ(book.order_count(), 0u);
    EXPECT_FALSE(book.best_ask().has_value());
    EXPECT_EQ(book.volume_at(Side::Sell, 100), 0u);
    EXPECT_EQ(book.volume_at(Side::Sell, 101), 0u);

    EXPECT_TRUE(book.add_limit(4, Side::Buy, 99, 3).empty());
    EXPECT_TRUE(book.add_limit(5, Side::Sell, 102, 3).empty());
    EXPECT_EQ(book.best_bid(), 99);
    EXPECT_EQ(book.best_ask(), 102);
}

// ---------------------------------------------------------------------------
// Edge cases: many orders at one price
// ---------------------------------------------------------------------------

// 1,000 orders at one level fill strictly in arrival order, and a partial fill stops at
// the right order. Catches any FIFO bug that only shows up with a long queue.
TEST(OrderBookEdge, ManyOrdersAtOnePriceFillInArrivalOrder) {
    OrderBook book;
    constexpr ob::OrderId kOrders = 1000;
    for (ob::OrderId id = 1; id <= kOrders; ++id) {
        ASSERT_TRUE(book.add_limit(id, Side::Sell, 100, 2).empty());
    }
    EXPECT_EQ(book.order_count(), kOrders);
    EXPECT_EQ(book.volume_at(Side::Sell, 100), 2000u);

    // 1,001 lots: orders 1..500 fill completely, order 501 fills 1 of its 2.
    auto trades = book.add_limit(5000, Side::Buy, 100, 1001);
    ASSERT_EQ(trades.size(), 501u);
    for (std::size_t i = 0; i < trades.size(); ++i) {
        EXPECT_EQ(trades[i].maker_id, i + 1) << "trade " << i;
        EXPECT_EQ(trades[i].price, 100);
    }
    EXPECT_EQ(trades.back().quantity, 1u);
    EXPECT_EQ(book.volume_at(Side::Sell, 100), 999u);
    EXPECT_EQ(book.order_count(), 500u);  // 501..1000; the buyer was filled completely
    EXPECT_FALSE(book.contains(5000));
}

// Cancelling orders from the front, middle and back of a long queue removes exactly those
// orders; everyone else keeps their relative order.
TEST(OrderBookEdge, CancelsInsideLongQueueKeepFifoOfTheRest) {
    OrderBook book;
    for (ob::OrderId id = 1; id <= 10; ++id) book.add_limit(id, Side::Buy, 100, 1);
    EXPECT_TRUE(book.cancel(1));   // front
    EXPECT_TRUE(book.cancel(5));   // middle
    EXPECT_TRUE(book.cancel(10));  // back
    EXPECT_EQ(book.volume_at(Side::Buy, 100), 7u);

    auto trades = book.add_market(99, Side::Sell, 7);
    ASSERT_EQ(trades.size(), 7u);
    const ob::OrderId expected[] = {2, 3, 4, 6, 7, 8, 9};
    for (std::size_t i = 0; i < 7; ++i) EXPECT_EQ(trades[i].maker_id, expected[i]);
    EXPECT_FALSE(book.best_bid().has_value());  // level removed once its last order went
}

// ---------------------------------------------------------------------------
// Edge cases: full versus partial fills
// ---------------------------------------------------------------------------

// Equal sizes: one trade, both orders done, the level disappears, nothing rests.
TEST(OrderBookEdge, ExactFullFillRemovesBothOrders) {
    OrderBook book;
    book.add_limit(1, Side::Buy, 100, 7);
    auto trades = book.add_limit(2, Side::Sell, 100, 7);
    ASSERT_EQ(trades.size(), 1u);
    EXPECT_EQ(trades[0].maker_id, 1u);
    EXPECT_EQ(trades[0].taker_id, 2u);
    EXPECT_EQ(trades[0].quantity, 7u);
    EXPECT_EQ(book.order_count(), 0u);
    EXPECT_FALSE(book.best_bid().has_value());
    EXPECT_FALSE(book.best_ask().has_value());
}

// A partially filled maker stays at the FRONT of its level: the next taker hits it first,
// before orders that arrived after it. (Partial fills must not cost time priority.)
TEST(OrderBookEdge, PartiallyFilledMakerKeepsPriority) {
    OrderBook book;
    book.add_limit(1, Side::Sell, 100, 10);
    book.add_limit(2, Side::Sell, 100, 10);
    book.add_limit(3, Side::Buy, 100, 4);  // 1 has 6 left

    auto trades = book.add_limit(4, Side::Buy, 100, 8);
    ASSERT_EQ(trades.size(), 2u);
    EXPECT_EQ(trades[0].maker_id, 1u);
    EXPECT_EQ(trades[0].quantity, 6u);  // the rest of order 1
    EXPECT_EQ(trades[1].maker_id, 2u);
    EXPECT_EQ(trades[1].quantity, 2u);
    EXPECT_EQ(book.volume_at(Side::Sell, 100), 8u);
}

// One taker can fully fill some makers and partially fill the last one. Quantities across
// all trades add up to the taker's size, and the last maker's remainder is correct.
TEST(OrderBookEdge, TakerFullyFilledAcrossMakersLastOnePartial) {
    OrderBook book;
    book.add_limit(1, Side::Buy, 101, 3);
    book.add_limit(2, Side::Buy, 100, 3);
    book.add_limit(3, Side::Buy, 100, 3);

    auto trades = book.add_limit(4, Side::Sell, 100, 5);
    ASSERT_EQ(trades.size(), 2u);
    EXPECT_EQ(trades[0].maker_id, 1u);
    EXPECT_EQ(trades[0].price, 101);
    EXPECT_EQ(trades[0].quantity, 3u);
    EXPECT_EQ(trades[1].maker_id, 2u);
    EXPECT_EQ(trades[1].price, 100);
    EXPECT_EQ(trades[1].quantity, 2u);
    EXPECT_FALSE(book.contains(4));  // taker fully filled, nothing rests
    EXPECT_EQ(book.best_ask(), std::nullopt);
    EXPECT_EQ(book.best_bid(), 100);
    EXPECT_EQ(book.volume_at(Side::Buy, 100), 4u);  // 1 left on order 2, 3 on order 3
}

// A partially filled limit taker rests its remainder under its own id; it is a normal
// resting order afterwards (it can be cancelled).
TEST(OrderBookEdge, PartiallyFilledTakerRemainderIsCancellable) {
    OrderBook book;
    book.add_limit(1, Side::Sell, 100, 3);
    auto trades = book.add_limit(2, Side::Buy, 100, 10);
    ASSERT_EQ(trades.size(), 1u);
    EXPECT_TRUE(book.contains(2));
    EXPECT_EQ(book.volume_at(Side::Buy, 100), 7u);
    EXPECT_TRUE(book.cancel(2));
    EXPECT_EQ(book.order_count(), 0u);
    EXPECT_FALSE(book.best_bid().has_value());
}

// A market order larger than the whole opposite side sweeps every level, then the
// remainder is dropped (it is not added to the book under its id).
TEST(OrderBookEdge, MarketOrderPartiallyFilledDropsRemainder) {
    OrderBook book;
    book.add_limit(1, Side::Sell, 100, 2);
    book.add_limit(2, Side::Sell, 105, 3);
    auto trades = book.add_market(3, Side::Buy, 50);
    ASSERT_EQ(trades.size(), 2u);
    EXPECT_EQ(trades[0].price, 100);
    EXPECT_EQ(trades[1].price, 105);  // market orders have no limit price
    EXPECT_EQ(trades[0].quantity + trades[1].quantity, 5u);
    EXPECT_FALSE(book.contains(3));
    EXPECT_EQ(book.order_count(), 0u);
    EXPECT_FALSE(book.best_bid().has_value());
}

// ---------------------------------------------------------------------------
// Edge cases: modify that trades across several levels
// ---------------------------------------------------------------------------

// Repricing a resting buy through three ask levels: it sweeps the two levels its new
// price reaches (best first, each at the maker's price), rests the remainder at its new
// price under the same id, and leaves the level beyond its limit untouched.
TEST(OrderBookEdge, ModifySweepsMultipleLevelsThenRests) {
    OrderBook book;
    book.add_limit(1, Side::Sell, 100, 5);
    book.add_limit(2, Side::Sell, 101, 5);
    book.add_limit(3, Side::Sell, 101, 5);
    book.add_limit(4, Side::Sell, 102, 5);
    book.add_limit(10, Side::Buy, 95, 5);

    auto trades = book.modify(10, 101, 18);
    ASSERT_EQ(trades.size(), 3u);
    EXPECT_EQ(trades[0].maker_id, 1u);
    EXPECT_EQ(trades[0].price, 100);
    EXPECT_EQ(trades[1].maker_id, 2u);
    EXPECT_EQ(trades[1].price, 101);
    EXPECT_EQ(trades[2].maker_id, 3u);
    EXPECT_EQ(trades[2].price, 101);
    for (const auto& t : trades) {
        EXPECT_EQ(t.taker_id, 10u);
        EXPECT_EQ(t.quantity, 5u);
    }

    EXPECT_TRUE(book.contains(10));
    EXPECT_EQ(book.best_bid(), 101);  // 3 left over, at the new price
    EXPECT_EQ(book.volume_at(Side::Buy, 101), 3u);
    EXPECT_EQ(book.volume_at(Side::Buy, 95), 0u);  // old level is gone
    EXPECT_EQ(book.best_ask(), 102);
    EXPECT_EQ(book.volume_at(Side::Sell, 102), 5u);
}

// A sell repriced down through every bid level is fully filled: it never rests, and both
// sides of the book end up empty.
TEST(OrderBookEdge, ModifyFullyFilledAcrossLevelsLeavesNothingResting) {
    OrderBook book;
    book.add_limit(1, Side::Buy, 100, 4);
    book.add_limit(2, Side::Buy, 99, 4);
    book.add_limit(3, Side::Buy, 98, 2);
    book.add_limit(10, Side::Sell, 110, 10);

    auto trades = book.modify(10, 98, 10);
    ASSERT_EQ(trades.size(), 3u);
    EXPECT_EQ(trades[0].price, 100);
    EXPECT_EQ(trades[1].price, 99);
    EXPECT_EQ(trades[2].price, 98);
    EXPECT_EQ(trades[2].quantity, 2u);
    EXPECT_FALSE(book.contains(10));
    EXPECT_EQ(book.order_count(), 0u);
    EXPECT_FALSE(book.best_bid().has_value());
    EXPECT_FALSE(book.best_ask().has_value());
}

// The modifying order trades only against the opposite side, never its own: orders on
// its own side keep their places, and its own old level is cleaned up.
TEST(OrderBookEdge, ModifyAcrossLevelsDoesNotTouchOwnSide) {
    OrderBook book;
    book.add_limit(1, Side::Buy, 99, 5);   // same side, other level
    book.add_limit(2, Side::Buy, 98, 5);   // the order we will move
    book.add_limit(3, Side::Sell, 100, 2);
    book.add_limit(4, Side::Sell, 101, 2);

    auto trades = book.modify(2, 101, 5);
    ASSERT_EQ(trades.size(), 2u);
    EXPECT_EQ(trades[0].maker_id, 3u);
    EXPECT_EQ(trades[1].maker_id, 4u);
    EXPECT_EQ(book.volume_at(Side::Buy, 99), 5u);  // order 1 untouched
    EXPECT_EQ(book.volume_at(Side::Buy, 98), 0u);
    EXPECT_EQ(book.volume_at(Side::Buy, 101), 1u);
    EXPECT_EQ(book.best_bid(), 101);
    EXPECT_FALSE(book.best_ask().has_value());
}

// ---------------------------------------------------------------------------------------------
// Replay API: add_resting, reduce, find, depth, check_invariants
// ---------------------------------------------------------------------------------------------

TEST(OrderBookReplay, AddRestingNeverMatchesEvenWhenCrossed) {
    OrderBook book;
    ASSERT_TRUE(book.add_resting(1, Side::Sell, 100, 10));
    ASSERT_TRUE(book.add_resting(2, Side::Buy, 101, 5));  // would cross with add_limit
    EXPECT_EQ(book.order_count(), 2u);
    EXPECT_EQ(book.best_bid(), 101);
    EXPECT_EQ(book.best_ask(), 100);
    EXPECT_EQ(book.volume_at(Side::Sell, 100), 10u);
    EXPECT_TRUE(book.check_invariants());
}

TEST(OrderBookReplay, AddRestingRejectsDuplicateAndInvalidOrders) {
    OrderBook book;
    ASSERT_TRUE(book.add_resting(1, Side::Buy, 100, 10));
    EXPECT_FALSE(book.add_resting(1, Side::Sell, 105, 3));  // duplicate id
    EXPECT_FALSE(book.add_resting(2, Side::Buy, 0, 10));    // price <= 0
    EXPECT_FALSE(book.add_resting(3, Side::Buy, 100, 0));   // zero quantity
    EXPECT_EQ(book.order_count(), 1u);
    EXPECT_EQ(book.volume_at(Side::Buy, 100), 10u);
}

TEST(OrderBookReplay, ReduceKeepsTimePriority) {
    OrderBook book;
    book.add_resting(1, Side::Sell, 100, 10);
    book.add_resting(2, Side::Sell, 100, 10);
    EXPECT_EQ(book.reduce(1, 4), OrderBook::ReduceResult::Reduced);
    EXPECT_EQ(book.find(1)->quantity, 6u);
    // Order 1 is still first in the queue: a taker for 6 fills only order 1.
    const auto trades = book.add_limit(3, Side::Buy, 100, 6);
    ASSERT_EQ(trades.size(), 1u);
    EXPECT_EQ(trades[0].maker_id, 1u);
    EXPECT_FALSE(book.contains(1));
    EXPECT_TRUE(book.check_invariants());
}

TEST(OrderBookReplay, ReduceToZeroRemovesOrderAndEmptyLevel) {
    OrderBook book;
    book.add_resting(1, Side::Buy, 100, 10);
    book.add_resting(2, Side::Buy, 99, 5);
    EXPECT_EQ(book.reduce(1, 10), OrderBook::ReduceResult::Removed);
    EXPECT_FALSE(book.contains(1));
    EXPECT_EQ(book.best_bid(), 99);
    EXPECT_EQ(book.volume_at(Side::Buy, 100), 0u);
    EXPECT_TRUE(book.check_invariants());
}

TEST(OrderBookReplay, ReduceRejectsUnknownTooLargeAndZero) {
    OrderBook book;
    book.add_resting(1, Side::Buy, 100, 10);
    EXPECT_EQ(book.reduce(42, 1), OrderBook::ReduceResult::UnknownId);
    EXPECT_EQ(book.reduce(1, 11), OrderBook::ReduceResult::TooLarge);
    EXPECT_EQ(book.reduce(1, 0), OrderBook::ReduceResult::ZeroQuantity);
    EXPECT_EQ(book.find(1)->quantity, 10u);  // unchanged
}

TEST(OrderBookReplay, FindReturnsSidePriceAndRemainingQuantity) {
    OrderBook book;
    book.add_resting(7, Side::Sell, 2'915'200, 300);
    const auto o = book.find(7);
    ASSERT_TRUE(o.has_value());
    EXPECT_EQ(o->id, 7u);
    EXPECT_EQ(o->side, Side::Sell);
    EXPECT_EQ(o->price, 2'915'200);
    EXPECT_EQ(o->quantity, 300u);
    EXPECT_FALSE(book.find(8).has_value());
}

TEST(OrderBookReplay, DepthAggregatesBestLevelsFirst) {
    OrderBook book;
    book.add_resting(1, Side::Buy, 100, 10);
    book.add_resting(2, Side::Buy, 100, 5);
    book.add_resting(3, Side::Buy, 98, 1);
    book.add_resting(4, Side::Buy, 99, 2);
    book.add_resting(5, Side::Sell, 103, 7);
    book.add_resting(6, Side::Sell, 101, 4);

    const auto bids = book.depth(Side::Buy, 2);
    ASSERT_EQ(bids.size(), 2u);
    EXPECT_EQ(bids[0].price, 100);
    EXPECT_EQ(bids[0].quantity, 15u);
    EXPECT_EQ(bids[0].orders, 2u);
    EXPECT_EQ(bids[1].price, 99);

    const auto asks = book.depth(Side::Sell, 10);
    ASSERT_EQ(asks.size(), 2u);
    EXPECT_EQ(asks[0].price, 101);
    EXPECT_EQ(asks[1].price, 103);
    EXPECT_EQ(asks[1].quantity, 7u);
}

TEST(OrderBookReplay, InvariantsHoldAcrossMixedOperations) {
    OrderBook book;
    for (ob::OrderId id = 1; id <= 50; ++id) {
        const Side side = id % 2 == 0 ? Side::Buy : Side::Sell;
        const ob::Price price = side == Side::Buy ? 100 - static_cast<ob::Price>(id % 5)
                                                  : 101 + static_cast<ob::Price>(id % 5);
        ASSERT_TRUE(book.add_resting(id, side, price, 10));
    }
    for (ob::OrderId id = 1; id <= 50; id += 3) book.reduce(id, 10);
    for (ob::OrderId id = 2; id <= 50; id += 5) book.cancel(id);
    for (ob::OrderId id = 4; id <= 50; id += 7) book.reduce(id, 3);
    std::string error;
    EXPECT_TRUE(book.check_invariants(&error)) << error;
}
