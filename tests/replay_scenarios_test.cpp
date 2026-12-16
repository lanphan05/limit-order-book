// Synthetic integration tests (step 9): deterministic ITCH message sequences, replayed through
// the whole pipeline (BinaryFILE framing -> decoder -> stock filter -> replay engine ->
// OrderBook), each with a final book worked out by hand and asserted field by field.

#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <vector>

#include "itch_fixtures.hpp"
#include "orderbook/itch_replay.hpp"

using namespace ob::itch;
using namespace itch_fixtures;
using ob::OrderBook;
using ob::Price;
using ob::Side;

namespace {

constexpr std::uint16_t kLocate = 21;

// Dollars and cents to ITCH Price(4) / book ticks, in integers: px(150, 2) = $150.02 = 1'500'200.
constexpr std::uint32_t px(std::uint32_t dollars, std::uint32_t cents) {
    return dollars * 10'000 + cents * 100;
}

struct Level {
    Price price;
    std::uint64_t shares;
    std::size_t orders;
    bool operator==(const Level&) const = default;
};

std::vector<Level> levels(const OrderBook& book, Side side) {
    std::vector<Level> out;
    for (const auto& l : book.depth(side, 100)) out.push_back({l.price, l.quantity, l.orders});
    return out;
}

// Replays `msgs` for the stock TEST (locate 21) in 5-byte chunks, checking the book's invariants
// after every message. Fails the test on any decode error or replay problem.
void replay_scenario(SingleStockFilter& sink, std::vector<Msg> msgs, bool expect_clean = true) {
    msgs.insert(msgs.begin(), stock_directory(kLocate, "TEST", 1));
    const auto data = frames(msgs);
    MemorySource src(Bytes(data.data(), data.size()), 5);
    ReplayOptions opt;
    opt.check_every = 1;
    const ReplayReport rep = replay(src, sink, opt);
    EXPECT_TRUE(rep.complete());
    EXPECT_EQ(rep.decode_errors, 0u);
    EXPECT_EQ(rep.invariant_failures, 0u) << rep.first_invariant_error;
    if (expect_clean) {
        EXPECT_EQ(sink.stats().problems(), 0u);
    }
}

}  // namespace

// The example from the step 9 brief.
//   A: Buy  #100, 100 shares at $150.00
//   A: Sell #101, 200 shares at $150.05
//   E: Execute 30 shares from #100
//   X: Cancel 20 shares from #101
//   U: Replace #100 with #102, 50 shares at $150.02
TEST(Scenario, BriefExample) {
    SingleStockFilter sink("TEST");
    replay_scenario(sink, {add_order(kLocate, 100, 'B', 100, "TEST", px(150, 0), 10),
                           add_order(kLocate, 101, 'S', 200, "TEST", px(150, 5), 11),
                           executed(kLocate, 100, 30, 12), cancel(kLocate, 101, 20, 13),
                           replace(kLocate, 100, 102, 50, px(150, 2), 14)});
    const OrderBook& book = sink.book();

    EXPECT_EQ(book.best_bid(), 1'500'200);  // $150.02
    EXPECT_EQ(book.volume_at(Side::Buy, 1'500'200), 50u);
    EXPECT_EQ(book.best_ask(), 1'500'500);  // $150.05
    EXPECT_EQ(book.volume_at(Side::Sell, 1'500'500), 180u);

    EXPECT_FALSE(book.contains(100));  // removed by the replace
    ASSERT_TRUE(book.contains(101));
    EXPECT_EQ(book.find(101)->quantity, 180u);
    ASSERT_TRUE(book.contains(102));
    EXPECT_EQ(book.find(102)->side, Side::Buy);  // U carries no side: inherited from #100
    EXPECT_EQ(book.find(102)->quantity, 50u);
    EXPECT_EQ(book.order_count(), 2u);

    // The whole book, both sides: nothing else is left anywhere (the $150.00 level is gone).
    EXPECT_EQ(levels(book, Side::Buy), (std::vector<Level>{{1'500'200, 50, 1}}));
    EXPECT_EQ(levels(book, Side::Sell), (std::vector<Level>{{1'500'500, 180, 1}}));

    const ReplayStats& s = sink.stats();
    EXPECT_EQ(s.added_orders, 2u);
    EXPECT_EQ(s.executions, 1u);
    EXPECT_EQ(s.executed_shares_e, 30u);
    EXPECT_EQ(s.partial_cancels, 1u);
    EXPECT_EQ(s.cancelled_shares, 20u);
    EXPECT_EQ(s.replaced_orders, 1u);
    EXPECT_EQ(s.book_modifications, 5u);
}

// Several orders at one price: executions and cancels by reference, levels emptied and removed.
//   bids  #1 100 @ 10.00, #2 200 @ 10.00, #3 300 @ 10.00, #4 400 @ 9.99
//   asks  #5 500 @ 10.01, #6 600 @ 10.02
//   E 100 #1 (fully executed: removed), E 50 #2, X 300 #3 (fully cancelled: removed),
//   D #4 (the 9.99 level empties and is removed), C 100 #5 at $10.03 (a different trade price),
//   F #7 250 @ 10.02 (joins #6's level behind it)
TEST(Scenario, SameLevelExecutionsCancelsAndLevelRemoval) {
    SingleStockFilter sink("TEST");
    std::vector<Execution> execs;
    sink.execution_listener = [&](const Execution& e) { execs.push_back(e); };
    replay_scenario(sink, {add_order(kLocate, 1, 'B', 100, "TEST", px(10, 0), 10),
                           add_order(kLocate, 2, 'B', 200, "TEST", px(10, 0), 11),
                           add_order(kLocate, 3, 'B', 300, "TEST", px(10, 0), 12),
                           add_order(kLocate, 4, 'B', 400, "TEST", px(9, 99), 13),
                           add_order(kLocate, 5, 'S', 500, "TEST", px(10, 1), 14),
                           add_order(kLocate, 6, 'S', 600, "TEST", px(10, 2), 15),
                           executed(kLocate, 1, 100, 16), executed(kLocate, 2, 50, 17),
                           cancel(kLocate, 3, 300, 18), del(kLocate, 4, 19),
                           executed_with_price(kLocate, 5, 100, 'Y', px(10, 3), 20),
                           add_order_mpid(kLocate, 7, 'S', 250, "TEST", px(10, 2), "MPID", 21)});
    const OrderBook& book = sink.book();
    EXPECT_EQ(levels(book, Side::Buy), (std::vector<Level>{{100'000, 150, 1}}));
    EXPECT_EQ(levels(book, Side::Sell), (std::vector<Level>{{100'100, 400, 1}, {100'200, 850, 2}}));
    EXPECT_EQ(book.order_count(), 4u);  // #2, #5, #6, #7
    for (const ob::OrderId gone : {1u, 3u, 4u}) EXPECT_FALSE(book.contains(gone)) << gone;
    EXPECT_EQ(book.find(2)->quantity, 150u);
    EXPECT_EQ(book.find(5)->quantity, 400u);

    ASSERT_EQ(execs.size(), 3u);
    EXPECT_EQ(execs[2].order_ref, 5u);
    EXPECT_EQ(execs[2].resting_price, 100'100);    // the order stays at its display price
    EXPECT_EQ(execs[2].execution_price, 100'300);  // the trade printed at $10.03
    EXPECT_EQ(sink.stats().c_price_differs, 1u);
    EXPECT_EQ(sink.stats().orders_removed_by_execution_or_cancel, 2u);  // #1 and #3
}

// Replacement at the same price loses priority; at a different price it moves level. Priority
// is observed through a live market order on the replayed book, which fills in FIFO order.
TEST(Scenario, ReplacementsLosePriorityAtTheSameOrADifferentPrice) {
    SingleStockFilter sink("TEST");
    replay_scenario(sink, {add_order(kLocate, 1, 'S', 100, "TEST", px(20, 0), 10),
                           add_order(kLocate, 2, 'S', 100, "TEST", px(20, 0), 11),
                           add_order(kLocate, 3, 'S', 100, "TEST", px(20, 1), 12),
                           replace(kLocate, 1, 11, 100, px(20, 0), 13),     // same price
                           replace(kLocate, 3, 13, 300, px(19, 99), 14)});  // new price
    OrderBook book = sink.book();  // a copy: live matching must not touch the replay state
    EXPECT_EQ(levels(book, Side::Sell), (std::vector<Level>{{199'900, 300, 1}, {200'000, 200, 2}}));
    const auto trades = book.add_market(999, Side::Buy, 450);
    ASSERT_EQ(trades.size(), 3u);
    EXPECT_EQ(trades[0].maker_id, 13u);  // best price first
    EXPECT_EQ(trades[1].maker_id, 2u);   // then #2, now ahead of the replaced #1 ...
    EXPECT_EQ(trades[2].maker_id, 11u);  // ... which went to the back as #11
    EXPECT_EQ(trades[2].quantity, 50u);
}

// Bad references and quantities are counted and leave the book exactly as it was.
TEST(Scenario, BadMessagesLeaveAKnownBookUnchanged) {
    SingleStockFilter sink("TEST");
    replay_scenario(sink,
                    {add_order(kLocate, 1, 'B', 100, "TEST", px(5, 0), 10),
                     add_order(kLocate, 1, 'B', 999, "TEST", px(5, 10), 11),  // duplicate ref
                     executed(kLocate, 1, 101, 12),                           // more than remain
                     cancel(kLocate, 1, 0, 13),                               // zero shares
                     del(kLocate, 42, 14),                                    // unknown ref
                     replace(kLocate, 43, 44, 10, px(5, 0), 15),              // unknown original
                     add_order(kLocate, 2, 'S', 0, "TEST", px(5, 20), 16),    // zero shares
                     add_order(kLocate, 3, 'S', 10, "TEST", 0, 17)},          // zero price
                    /*expect_clean=*/false);
    const ReplayStats& s = sink.stats();
    EXPECT_EQ(s.duplicate_add_ref, 1u);
    EXPECT_EQ(s.over_reduction, 1u);
    EXPECT_EQ(s.zero_share_reduction, 1u);
    EXPECT_EQ(s.unknown_ref, 2u);
    EXPECT_EQ(s.invalid_add, 2u);
    EXPECT_EQ(s.book_modifications, 1u);  // only the first add
    EXPECT_EQ(levels(sink.book(), Side::Buy), (std::vector<Level>{{50'000, 100, 1}}));
    EXPECT_TRUE(levels(sink.book(), Side::Sell).empty());
}

// Market-state-aware validation: a book that is crossed before the open is only noted, one that
// is crossed during regular hours is flagged; an execution during a halt is flagged.
TEST(Scenario, MarketPhaseAndTradingStateAreTakenFromTheFeed) {
    SingleStockFilter sink("TEST");
    Msg halt = Msg().header('H', kLocate, 30).alpha("TEST", 8).ch('H').ch(' ').alpha("T1", 4);
    Msg resume = Msg().header('H', kLocate, 32).alpha("TEST", 8).ch('T').ch(' ').alpha("", 4);
    replay_scenario(sink, {add_order(kLocate, 1, 'B', 100, "TEST", px(10, 5), 10),
                           add_order(kLocate, 2, 'S', 100, "TEST", px(10, 0), 11),  // crossed
                           system_event('Q', 20),                                   // 09:30
                           del(kLocate, 2, 21),
                           add_order(kLocate, 3, 'S', 100, "TEST", px(10, 5), 22),  // locked
                           del(kLocate, 3, 23), halt, executed(kLocate, 1, 10, 31), resume,
                           executed(kLocate, 1, 10, 33), system_event('M', 40),
                           add_order(kLocate, 4, 'S', 100, "TEST", px(10, 1), 41)});  // crossed
    const ReplayStats& s = sink.stats();
    const auto pre = static_cast<std::size_t>(MarketPhase::PreMarket);
    const auto reg = static_cast<std::size_t>(MarketPhase::RegularHours);
    const auto post = static_cast<std::size_t>(MarketPhase::PostMarket);
    EXPECT_GE(s.crossed[pre], 1u);
    EXPECT_EQ(s.crossed[reg], 0u);
    EXPECT_GE(s.locked[reg], 1u);
    EXPECT_GE(s.crossed[post], 1u);
    EXPECT_EQ(s.halts, 1u);
    EXPECT_EQ(s.resumes, 1u);
    EXPECT_EQ(s.executions_while_halted, 1u);  // the one between H and T, not the one after
    EXPECT_EQ(sink.trading_state(), 'T');
    EXPECT_EQ(sink.book().find(1)->quantity, 80u);
}
