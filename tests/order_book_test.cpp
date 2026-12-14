#include "orderbook/order_book.hpp"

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
