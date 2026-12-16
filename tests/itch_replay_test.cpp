// Tests for stage 2: rebuilding one stock's order book from ITCH 5.0 messages.
// Inputs are hand-built binary fixtures (tests/itch_fixtures.hpp), decoded by the real decoder.

#include "orderbook/itch_replay.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <vector>

#include "itch_fixtures.hpp"
#include "orderbook/itch.hpp"
#include "orderbook/itch_stream.hpp"

using namespace ob::itch;
using namespace itch_fixtures;
using ob::OrderBook;
using ob::Side;

namespace {

constexpr std::uint16_t kAapl = 13;
constexpr std::uint16_t kMsft = 14;

// Decodes each fixture and feeds it to the replayer, in order.
void feed(Replayer& r, const std::vector<Msg>& msgs) {
    for (const Msg& m : msgs) {
        Message decoded;
        ASSERT_EQ(decode(Bytes(m.bytes.data(), m.bytes.size()), decoded).status, DecodeStatus::Ok);
        r.on_message(decoded);
    }
}

// A replayer for AAPL that has already seen the Stock Directory.
Replayer aapl() {
    Replayer r("AAPL");
    feed(r, {stock_directory(kMsft, "MSFT"), stock_directory(kAapl, "AAPL")});
    return r;
}

}  // namespace

TEST(Replay, StockDirectoryRegistersSymbolsAndSelectsTheTicker) {
    Replayer r = aapl();
    EXPECT_EQ(r.locate(), kAapl);
    EXPECT_EQ(r.directory().size(), 2u);
    EXPECT_EQ(r.directory().locate("MSFT"), kMsft);
}

TEST(Replay, MessagesBeforeTheDirectoryOrForOtherStocksAreIgnored) {
    Replayer r("AAPL");
    feed(r, {add_order(kAapl, 1, 'B', 100, "AAPL", 1'000'000)});  // locate not known yet
    feed(r, {stock_directory(kAapl, "AAPL"), stock_directory(kMsft, "MSFT")});
    feed(r, {add_order(kMsft, 2, 'B', 100, "MSFT", 1'000'000)});
    EXPECT_EQ(r.book().order_count(), 0u);
    EXPECT_EQ(r.stats().added_orders, 0u);
}

TEST(Replay, AddAndAddWithMpidInsertPassivelyWithIntegerPrices) {
    Replayer r = aapl();
    feed(r, {add_order(kAapl, 100, 'B', 500, "AAPL", 2'915'200),
             add_order_mpid(kAapl, 101, 'S', 200, "AAPL", 2'915'300, "GSCO")});
    EXPECT_EQ(r.book().best_bid(), 2'915'200);  // $291.52 in Price(4) = 2,915,200 ticks
    EXPECT_EQ(r.book().best_ask(), 2'915'300);
    const auto o = r.book().find(100);  // the ITCH order reference is the book's order id
    ASSERT_TRUE(o.has_value());
    EXPECT_EQ(o->side, Side::Buy);
    EXPECT_EQ(o->quantity, 500u);
    EXPECT_EQ(r.stats().added_orders, 2u);
    EXPECT_EQ(r.stats().added_shares, 700u);
    EXPECT_EQ(r.stats().messages['F'], 1u);
}

TEST(Replay, CrossingAddDoesNotGenerateArtificialMatches) {
    Replayer r = aapl();
    feed(r, {add_order(kAapl, 1, 'S', 100, "AAPL", 1'000'000),
             add_order(kAapl, 2, 'B', 100, "AAPL", 1'000'100)});  // bid above ask
    EXPECT_EQ(r.book().order_count(), 2u);                        // both rest: no fill was invented
    EXPECT_EQ(r.stats().crossed[static_cast<int>(MarketPhase::PreMarket)], 1u);
    EXPECT_TRUE(r.stats().first_crossed_ns.has_value());
}

TEST(Replay, ExecutionReducesAtTheRestingPriceAndKeepsPriority) {
    Replayer r = aapl();
    std::vector<Execution> fills;
    r.execution_listener = [&](const Execution& e) { fills.push_back(e); };
    feed(r, {add_order(kAapl, 1, 'S', 300, "AAPL", 1'000'000),
             add_order(kAapl, 2, 'S', 300, "AAPL", 1'000'000), executed(kAapl, 1, 100)});
    EXPECT_EQ(r.book().find(1)->quantity, 200u);
    ASSERT_EQ(fills.size(), 1u);
    EXPECT_FALSE(fills[0].with_price);
    EXPECT_EQ(fills[0].side, Side::Sell);
    EXPECT_EQ(fills[0].resting_price, 1'000'000);
    EXPECT_EQ(fills[0].execution_price, 1'000'000);
    EXPECT_EQ(fills[0].match_number, 9001u);
    EXPECT_EQ(r.stats().executed_shares_e, 100u);

    // Order 1 is still at the front of its level.
    OrderBook copy = r.book();
    const auto trades = copy.add_limit(99, Side::Buy, 1'000'000, 200);
    ASSERT_EQ(trades.size(), 1u);
    EXPECT_EQ(trades[0].maker_id, 1u);
}

TEST(Replay, ExecutionWithPriceKeepsTheExecutionPriceSeparate) {
    Replayer r = aapl();
    std::vector<Execution> fills;
    r.execution_listener = [&](const Execution& e) { fills.push_back(e); };
    feed(r, {add_order(kAapl, 1, 'B', 300, "AAPL", 1'000'000),
             executed_with_price(kAapl, 1, 100, 'Y', 999'900),
             executed_with_price(kAapl, 1, 50, 'N', 1'000'000)});
    ASSERT_EQ(fills.size(), 2u);
    EXPECT_TRUE(fills[0].with_price);
    EXPECT_TRUE(fills[0].printable);
    EXPECT_EQ(fills[0].resting_price, 1'000'000);
    EXPECT_EQ(fills[0].execution_price, 999'900);
    EXPECT_FALSE(fills[1].printable);

    // The resting order stays at its own display price; only its size changes.
    EXPECT_EQ(r.book().best_bid(), 1'000'000);
    EXPECT_EQ(r.book().find(1)->quantity, 150u);
    EXPECT_EQ(r.stats().executed_shares_c_printable, 100u);
    EXPECT_EQ(r.stats().executed_shares_c_non_printable, 50u);
    EXPECT_EQ(r.stats().c_price_differs, 1u);
}

TEST(Replay, FullyExecutedOrderIsRemoved) {
    Replayer r = aapl();
    feed(r, {add_order(kAapl, 1, 'B', 100, "AAPL", 1'000'000), executed(kAapl, 1, 60),
             executed_with_price(kAapl, 1, 40, 'Y', 1'000'100)});
    EXPECT_FALSE(r.book().contains(1));
    EXPECT_FALSE(r.book().best_bid().has_value());
    EXPECT_EQ(r.stats().orders_removed_by_execution_or_cancel, 1u);
}

TEST(Replay, PartialCancelThenFullCancelThenDelete) {
    Replayer r = aapl();
    feed(r, {add_order(kAapl, 1, 'S', 100, "AAPL", 1'000'000),
             add_order(kAapl, 2, 'S', 100, "AAPL", 1'000'100), cancel(kAapl, 1, 30)});
    EXPECT_EQ(r.book().find(1)->quantity, 70u);
    feed(r, {cancel(kAapl, 1, 70)});  // cancels what is left: the order is gone
    EXPECT_FALSE(r.book().contains(1));
    feed(r, {del(kAapl, 2)});
    EXPECT_EQ(r.book().order_count(), 0u);
    EXPECT_EQ(r.stats().cancelled_shares, 100u);
    EXPECT_EQ(r.stats().deleted_orders, 1u);
    EXPECT_EQ(r.stats().problems(), 0u);
}

TEST(Replay, ReplaceInheritsSideTakesNewRefPriceSizeAndLosesPriority) {
    Replayer r = aapl();
    feed(r, {add_order(kAapl, 1, 'B', 100, "AAPL", 1'000'000),
             add_order(kAapl, 2, 'B', 100, "AAPL", 1'000'100),
             // Replace order 2 at order 1's price: it must queue behind order 1.
             replace(kAapl, 2, 3, 250, 1'000'000)});
    EXPECT_FALSE(r.book().contains(2));
    const auto o = r.book().find(3);
    ASSERT_TRUE(o.has_value());
    EXPECT_EQ(o->side, Side::Buy);  // inherited: U carries no side
    EXPECT_EQ(o->price, 1'000'000);
    EXPECT_EQ(o->quantity, 250u);
    EXPECT_EQ(r.book().volume_at(Side::Buy, 1'000'000), 350u);
    EXPECT_FALSE(r.book().volume_at(Side::Buy, 1'000'100));

    OrderBook copy = r.book();
    const auto trades = copy.add_limit(99, Side::Sell, 1'000'000, 100);
    ASSERT_EQ(trades.size(), 1u);
    EXPECT_EQ(trades[0].maker_id, 1u);  // the original order 1 is ahead of the replacement

    // Later messages use the new reference; the old one is dead.
    feed(r, {executed(kAapl, 3, 50), del(kAapl, 2)});
    EXPECT_EQ(r.book().find(3)->quantity, 200u);
    EXPECT_EQ(r.stats().unknown_ref, 1u);
    EXPECT_EQ(r.stats().replaced_orders, 1u);
}

TEST(Replay, ReplaceEvenAtTheSamePriceLosesPriority) {
    Replayer r = aapl();
    feed(r,
         {add_order(kAapl, 1, 'S', 100, "AAPL", 1'000'000),
          add_order(kAapl, 2, 'S', 100, "AAPL", 1'000'000), replace(kAapl, 1, 10, 100, 1'000'000)});
    OrderBook copy = r.book();
    const auto trades = copy.add_limit(99, Side::Buy, 1'000'000, 100);
    ASSERT_EQ(trades.size(), 1u);
    EXPECT_EQ(trades[0].maker_id, 2u);
}

TEST(Replay, BadReferencesAreCountedAndLeaveTheBookUnchanged) {
    Replayer r = aapl();
    feed(r, {add_order(kAapl, 1, 'B', 100, "AAPL", 1'000'000),
             add_order(kAapl, 1, 'S', 50, "AAPL", 1'000'500),  // duplicate ref
             executed(kAapl, 2, 10),                           // unknown ref
             cancel(kAapl, 1, 101),                            // more than remains
             replace(kAapl, 7, 8, 10, 1'000'000),              // unknown original
             add_order(kAapl, 5, 'S', 10, "AAPL", 1'000'500),
             replace(kAapl, 1, 5, 10, 1'000'000)});  // new ref already live
    const ReplayStats& s = r.stats();
    EXPECT_EQ(s.duplicate_add_ref, 1u);
    EXPECT_EQ(s.unknown_ref, 2u);
    EXPECT_EQ(s.over_reduction, 1u);
    EXPECT_EQ(s.replace_ref_reused, 1u);
    EXPECT_EQ(r.book().find(1)->quantity, 100u);
    EXPECT_EQ(r.book().find(1)->side, Side::Buy);
    EXPECT_EQ(r.book().find(5)->side, Side::Sell);
}

TEST(Replay, FeedOrderMatters) {
    // A delete that arrives before its add is an unknown ref; the add then rests normally.
    Replayer r = aapl();
    feed(r, {del(kAapl, 1), add_order(kAapl, 1, 'B', 100, "AAPL", 1'000'000)});
    EXPECT_EQ(r.stats().unknown_ref, 1u);
    EXPECT_TRUE(r.book().contains(1));
}

TEST(Replay, LockedAndCrossedAreSplitByMarketPhase) {
    Replayer r = aapl();
    feed(r, {add_order(kAapl, 1, 'S', 100, "AAPL", 1'000'000),
             add_order(kAapl, 2, 'B', 100, "AAPL", 1'000'000),  // locked, pre-market
             system_event('Q'), del(kAapl, 2),
             add_order(kAapl, 3, 'B', 100, "AAPL", 1'000'100),  // crossed, regular hours
             system_event('M'), del(kAapl, 3)});
    const ReplayStats& s = r.stats();
    EXPECT_EQ(s.locked[static_cast<int>(MarketPhase::PreMarket)], 1u);
    EXPECT_EQ(s.crossed[static_cast<int>(MarketPhase::RegularHours)], 1u);
    EXPECT_EQ(s.crossed[static_cast<int>(MarketPhase::PostMarket)], 0u);
    EXPECT_EQ(r.phase(), MarketPhase::PostMarket);
}

TEST(Replay, StreamReplayRunsChecksAndSnapshots) {
    const auto data = frames({
        system_event('O', 1),
        stock_directory(kAapl, "AAPL", 2),
        stock_directory(kMsft, "MSFT", 2),
        add_order(kAapl, 100, 'B', 500, "AAPL", 2'915'200, 3),
        add_order(kMsft, 200, 'S', 50, "MSFT", 1'575'000, 3),
        add_order(kAapl, 101, 'S', 300, "AAPL", 2'915'400, 4),
        executed(kAapl, 100, 100, 5),
        executed_with_price(kAapl, 100, 50, 'N', 2'915'100, 6),
        cancel(kAapl, 100, 50, 7),
        replace(kAapl, 100, 102, 300, 2'915'300, 8),
        executed_with_price(kAapl, 102, 120, 'Y', 2'915'300, 9),
        del(kAapl, 102, 10),
        del(kAapl, 101, 11),
    });
    MemorySource src(Bytes(data.data(), data.size()), /*max_chunk=*/7);
    Replayer r("AAPL");
    std::vector<std::size_t> snapshot_sizes;
    ReplayOptions opt;
    opt.check_every = 1;
    opt.snapshot_every = 3;
    opt.on_snapshot = [&](const Replayer& rp) {
        snapshot_sizes.push_back(rp.book().order_count());
    };
    const ReplayReport rep = replay(src, r, opt);

    EXPECT_EQ(rep.frames, 13u);
    EXPECT_EQ(rep.decode_errors, 0u);
    EXPECT_EQ(rep.applied_messages, 9u);   // AAPL messages only
    EXPECT_EQ(rep.invariant_checks, 10u);  // 9 + the final check
    EXPECT_EQ(rep.invariant_failures, 0u);
    EXPECT_EQ(snapshot_sizes, (std::vector<std::size_t>{2, 2, 0}));
    EXPECT_EQ(r.stats().problems(), 0u);
    EXPECT_EQ(r.book().order_count(), 0u);
    EXPECT_EQ(r.stats().added_shares, 800u);
    EXPECT_EQ(r.stats().executed_shares_e, 100u);
    EXPECT_EQ(r.stats().executed_shares_c_printable, 120u);
    EXPECT_EQ(r.stats().executed_shares_c_non_printable, 50u);
    EXPECT_EQ(r.stats().cancelled_shares, 50u);
}
