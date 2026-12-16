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
void feed(SingleStockFilter& r, const std::vector<Msg>& msgs) {
    for (const Msg& m : msgs) {
        Message decoded;
        ASSERT_EQ(decode(Bytes(m.bytes.data(), m.bytes.size()), decoded).status, DecodeStatus::Ok);
        r.on_message(decoded);
    }
}

// A replayer for AAPL that has already seen the Stock Directory.
SingleStockFilter aapl() {
    SingleStockFilter r("AAPL");
    feed(r, {stock_directory(kMsft, "MSFT"), stock_directory(kAapl, "AAPL")});
    return r;
}

}  // namespace

TEST(Replay, StockDirectoryRegistersSymbolsAndSelectsTheTicker) {
    SingleStockFilter r = aapl();
    EXPECT_EQ(r.locate(), kAapl);
    EXPECT_EQ(r.directory().size(), 2u);
    EXPECT_EQ(r.directory().locate("MSFT"), kMsft);
}

TEST(Replay, MessagesBeforeTheDirectoryAreHeldAndOtherStocksIgnored) {
    SingleStockFilter r("AAPL");
    feed(r, {add_order(kAapl, 1, 'B', 100, "AAPL", 1'000'000)});  // locate not known yet: held
    EXPECT_EQ(r.pending().held(), 1u);
    EXPECT_EQ(r.book().order_count(), 0u);
    feed(r, {stock_directory(kAapl, "AAPL"), stock_directory(kMsft, "MSFT")});
    EXPECT_EQ(r.pending().held(), 0u);
    EXPECT_TRUE(r.book().contains(1));  // applied when AAPL resolved, not lost
    EXPECT_EQ(r.stats().applied_from_pending, 1u);
    feed(r, {add_order(kMsft, 2, 'B', 100, "MSFT", 1'000'000)});
    EXPECT_EQ(r.book().order_count(), 1u);
    EXPECT_EQ(r.stats().added_orders, 1u);
}

TEST(Replay, AddAndAddWithMpidInsertPassivelyWithIntegerPrices) {
    SingleStockFilter r = aapl();
    feed(r, {add_order(kAapl, 100, 'B', 500, "AAPL", 2'915'200),
             add_order_mpid(kAapl, 101, 'S', 200, "AAPL", 2'915'300, "GSCO")});
    EXPECT_EQ(r.book().best_bid(), 2'915'200);  // $291.52 in Price(4) = 2,915,200 ticks
    EXPECT_EQ(r.book().best_ask(), 2'915'300);
    const auto o = r.book().find(100);  // the ITCH order reference is the book's order id
    ASSERT_NE(o, nullptr);
    EXPECT_EQ(o->side, Side::Buy);
    EXPECT_EQ(o->quantity, 500u);
    EXPECT_EQ(r.stats().added_orders, 2u);
    EXPECT_EQ(r.stats().added_shares, 700u);
    EXPECT_EQ(r.stats().messages['F'], 1u);
}

TEST(Replay, CrossingAddDoesNotGenerateArtificialMatches) {
    SingleStockFilter r = aapl();
    feed(r, {add_order(kAapl, 1, 'S', 100, "AAPL", 1'000'000),
             add_order(kAapl, 2, 'B', 100, "AAPL", 1'000'100)});  // bid above ask
    EXPECT_EQ(r.book().order_count(), 2u);                        // both rest: no fill was invented
    EXPECT_EQ(r.stats().crossed[static_cast<int>(MarketPhase::PreMarket)], 1u);
    EXPECT_TRUE(r.stats().first_crossed_ns.has_value());
}

TEST(Replay, ExecutionReducesAtTheRestingPriceAndKeepsPriority) {
    SingleStockFilter r = aapl();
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
    SingleStockFilter r = aapl();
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
    SingleStockFilter r = aapl();
    feed(r, {add_order(kAapl, 1, 'B', 100, "AAPL", 1'000'000), executed(kAapl, 1, 60),
             executed_with_price(kAapl, 1, 40, 'Y', 1'000'100)});
    EXPECT_FALSE(r.book().contains(1));
    EXPECT_FALSE(r.book().best_bid().has_value());
    EXPECT_EQ(r.stats().orders_removed_by_execution_or_cancel, 1u);
}

TEST(Replay, PartialCancelThenFullCancelThenDelete) {
    SingleStockFilter r = aapl();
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
    SingleStockFilter r = aapl();
    feed(r, {add_order(kAapl, 1, 'B', 100, "AAPL", 1'000'000),
             add_order(kAapl, 2, 'B', 100, "AAPL", 1'000'100),
             // Replace order 2 at order 1's price: it must queue behind order 1.
             replace(kAapl, 2, 3, 250, 1'000'000)});
    EXPECT_FALSE(r.book().contains(2));
    const auto o = r.book().find(3);
    ASSERT_NE(o, nullptr);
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
    SingleStockFilter r = aapl();
    feed(r,
         {add_order(kAapl, 1, 'S', 100, "AAPL", 1'000'000),
          add_order(kAapl, 2, 'S', 100, "AAPL", 1'000'000), replace(kAapl, 1, 10, 100, 1'000'000)});
    OrderBook copy = r.book();
    const auto trades = copy.add_limit(99, Side::Buy, 1'000'000, 100);
    ASSERT_EQ(trades.size(), 1u);
    EXPECT_EQ(trades[0].maker_id, 2u);
}

TEST(Replay, BadReferencesAreCountedAndLeaveTheBookUnchanged) {
    SingleStockFilter r = aapl();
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
    SingleStockFilter r = aapl();
    feed(r, {del(kAapl, 1), add_order(kAapl, 1, 'B', 100, "AAPL", 1'000'000)});
    EXPECT_EQ(r.stats().unknown_ref, 1u);
    EXPECT_TRUE(r.book().contains(1));
}

TEST(Replay, LockedAndCrossedAreSplitByMarketPhase) {
    SingleStockFilter r = aapl();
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
    SingleStockFilter r("AAPL");
    std::vector<std::size_t> snapshot_sizes;
    ReplayOptions opt;
    opt.check_every = 1;
    opt.snapshot_every = 3;
    opt.on_snapshot = [&] { snapshot_sizes.push_back(r.book().order_count()); };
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

// ---------------------------------------------------------------------------------------------
// Symbol filtering
// ---------------------------------------------------------------------------------------------

TEST(Ticker, NormalizeTrimsUppercasesAndValidates) {
    EXPECT_EQ(normalize_ticker("aapl"), "AAPL");
    EXPECT_EQ(normalize_ticker("  MSFT "), "MSFT");
    EXPECT_FALSE(normalize_ticker("BRK A").has_value());      // ITCH symbols have no inner space
    EXPECT_EQ(normalize_ticker("agm.a"), "AGM.A");            // punctuation used by real symbols
    EXPECT_EQ(normalize_ticker("ABCDEFGH"), "ABCDEFGH");      // full 8-character field
    EXPECT_FALSE(normalize_ticker("ABCDEFGHI").has_value());  // longer than the ITCH field
    EXPECT_FALSE(normalize_ticker("").has_value());
    EXPECT_FALSE(normalize_ticker("   ").has_value());
    EXPECT_FALSE(normalize_ticker("AA\tPL").has_value());
}

TEST(Ticker, LocateComesFromTheFileNotAConstant) {
    // AAPL is locate 13 in the Dec 2019 file; here it is 4242. Nothing may assume 13.
    SingleStockFilter r("AAPL");
    feed(r, {stock_directory(4242, "AAPL"), add_order(4242, 1, 'B', 100, "AAPL", 1'000'000),
             add_order(13, 2, 'B', 100, "AAPL", 1'000'000)});  // locate 13 is not AAPL here
    EXPECT_EQ(r.locate(), 4242u);
    EXPECT_EQ(r.book().order_count(), 1u);
    EXPECT_TRUE(r.book().contains(1));
    EXPECT_EQ(r.other_stock_messages(), 1u);
}

TEST(Ticker, PaddedDirectorySymbolMatches) {
    // stock_directory() pads to 8 with spaces; a 1-letter and an 8-letter symbol both resolve.
    SingleStockFilter one("F");
    SingleStockFilter eight("ABCDEFGH");
    for (SingleStockFilter* r : {&one, &eight}) {
        feed(*r, {stock_directory(1, "F"), stock_directory(2, "ABCDEFGH")});
    }
    EXPECT_EQ(one.locate(), 1u);
    EXPECT_EQ(eight.locate(), 2u);
}

TEST(Ticker, OtherStocksNeverTouchTheBookEvenWithTheSameReference) {
    // Refs are unique per day in real files; even if another stock reused one, it must not
    // execute, cancel, delete or replace this stock's order.
    SingleStockFilter r = aapl();
    feed(r, {add_order(kAapl, 1, 'B', 100, "AAPL", 1'000'000), executed(kMsft, 1, 50),
             cancel(kMsft, 1, 10), replace(kMsft, 1, 2, 5, 1), del(kMsft, 1)});
    EXPECT_EQ(r.book().find(1)->quantity, 100u);
    EXPECT_EQ(r.stats().problems(), 0u);
    EXPECT_EQ(r.other_stock_messages(), 4u);
}

TEST(Ticker, UnknownTickerLeavesAnEmptyBookAndNoLocate) {
    SingleStockFilter r("ZZZZ");
    feed(r, {stock_directory(kAapl, "AAPL"), add_order(kAapl, 1, 'B', 100, "AAPL", 1'000'000)});
    EXPECT_FALSE(r.locate().has_value());
    EXPECT_EQ(r.book().order_count(), 0u);
    EXPECT_EQ(r.directory().size(), 1u);
}

TEST(Ticker, DirectorySuggestsSymbolsWithTheSamePrefix) {
    SingleStockFilter r("AAPX");
    feed(r, {stock_directory(1, "AAPL"), stock_directory(2, "AAL"), stock_directory(3, "MSFT"),
             stock_directory(4, "A")});
    EXPECT_EQ(r.directory().suggest("AAPX", 10), (std::vector<std::string>{"AAL", "AAPL"}));
    EXPECT_EQ(r.directory().suggest("AAPX", 1), (std::vector<std::string>{"AAL"}));
    EXPECT_TRUE(r.directory().suggest("QQQ", 10).empty());
}

TEST(Ticker, StopIfEndsTheReplayEarly) {
    // The tool stops when the market opens without the ticker in the directory.
    const auto data = frames({stock_directory(kAapl, "AAPL", 2), system_event('Q', 3),
                              add_order(kAapl, 1, 'B', 100, "AAPL", 1'000'000, 4)});
    MemorySource src(Bytes(data.data(), data.size()));
    SingleStockFilter r("ZZZZ");
    ReplayOptions opt;
    opt.stop_if = [&] { return !r.locate() && r.phase() != MarketPhase::PreMarket; };
    const ReplayReport rep = replay(src, r, opt);
    EXPECT_TRUE(rep.stopped_early);
    EXPECT_EQ(rep.frames, 2u);
}

// ---------------------------------------------------------------------------------------------
// All symbols, one book each
// ---------------------------------------------------------------------------------------------

TEST(MultiReplay, EachStockGetsItsOwnBook) {
    AllStocksFilter m;
    const std::vector<Msg> msgs = {
        stock_directory(kAapl, "AAPL"),
        stock_directory(kMsft, "MSFT"),
        add_order(kAapl, 1, 'B', 100, "AAPL", 2'915'200),
        add_order(kMsft, 2, 'S', 50, "MSFT", 1'575'000),
        add_order(kMsft, 3, 'B', 70, "MSFT", 1'574'900),
        executed(kAapl, 1, 40),
        replace(kMsft, 2, 4, 60, 1'575'100),
        del(kMsft, 3),
    };
    for (const Msg& msg : msgs) {
        Message decoded;
        ASSERT_EQ(decode(Bytes(msg.bytes.data(), msg.bytes.size()), decoded).status,
                  DecodeStatus::Ok);
        m.on_message(decoded);
    }
    EXPECT_EQ(m.symbol_count(), 2u);
    const ReplayEngine* aapl_book = m.find("AAPL");
    const ReplayEngine* msft_book = m.find("MSFT");
    ASSERT_NE(aapl_book, nullptr);
    ASSERT_NE(msft_book, nullptr);
    EXPECT_EQ(m.find(kAapl), aapl_book);
    EXPECT_EQ(aapl_book->symbol(), "AAPL");
    EXPECT_EQ(aapl_book->book().find(1)->quantity, 60u);
    EXPECT_FALSE(aapl_book->book().contains(2));  // MSFT's orders live in MSFT's book only
    EXPECT_EQ(msft_book->book().order_count(), 1u);
    EXPECT_EQ(msft_book->book().best_ask(), 1'575'100);
    EXPECT_FALSE(msft_book->book().best_bid().has_value());
    EXPECT_EQ(m.find("GOOG"), nullptr);
    std::string error;
    EXPECT_TRUE(m.check_invariants(&error)) << error;

    std::size_t visited = 0;
    m.for_each([&](const ReplayEngine& b) {
        ++visited;
        EXPECT_EQ(b.stats().problems(), 0u);
    });
    EXPECT_EQ(visited, 2u);
}

TEST(MultiReplay, MessagesForAnUnregisteredLocateAreHeldUntilTheirEntryArrives) {
    AllStocksFilter m;
    const auto data = frames({
        add_order(kAapl, 1, 'B', 100, "AAPL", 1'000'000, 1),  // before AAPL's directory entry
        stock_directory(kAapl, "AAPL", 2),
        stock_directory(kAapl, "DUPE", 2),  // second entry for the same locate: first wins
        add_order(kAapl, 2, 'B', 100, "AAPL", 1'000'000, 3),
        add_order(777, 3, 'S', 100, "ZZZZ", 1'000'000, 4),  // locate never registered
    });
    MemorySource src(Bytes(data.data(), data.size()));
    ReplayOptions opt;
    opt.check_every = 1;
    const ReplayReport rep = replay(src, m, opt);
    EXPECT_EQ(rep.applied_messages, 1u);  // directly; the early add is applied from pending
    EXPECT_EQ(rep.invariant_failures, 0u);
    EXPECT_EQ(m.unregistered_locate_messages(), 2u);
    EXPECT_EQ(m.duplicate_locate_entries(), 1u);
    EXPECT_EQ(m.find(kAapl)->symbol(), "AAPL");
    EXPECT_EQ(m.find(kAapl)->book().order_count(), 2u);  // order 1 was held, then applied
    EXPECT_EQ(m.find(kAapl)->stats().applied_from_pending, 1u);
    EXPECT_EQ(m.pending().held(), 1u);  // locate 777 never got an entry: still held, reported
}

TEST(Ticker, StockDirectoryLocateIsTwoBytesBigEndianAndSymbolIsSpacePadded) {
    // Locate 5,291 = 0x14AB needs both bytes; a 1-byte read would give 0x14 or 0xAB.
    const Msg m = stock_directory(5291, "MSFT");
    ASSERT_EQ(m.bytes.size(), 39u);
    EXPECT_EQ(m.bytes[1], 0x14);  // offset 1: stock locate, most significant byte first
    EXPECT_EQ(m.bytes[2], 0xAB);
    EXPECT_EQ(std::string(m.bytes.begin() + 11, m.bytes.begin() + 19), "MSFT    ");  // offset 11

    Message decoded;
    ASSERT_EQ(decode(Bytes(m.bytes.data(), m.bytes.size()), decoded).status, DecodeStatus::Ok);
    const auto* d = std::get_if<StockDirectory>(&decoded);
    ASSERT_NE(d, nullptr);
    EXPECT_EQ(d->header.stock_locate, 5291u);
    EXPECT_EQ(trim_symbol(d->stock), "MSFT");

    SingleStockFilter r("MSFT");
    r.on_message(decoded);
    EXPECT_EQ(r.locate(), 5291u);
}

// ---------------------------------------------------------------------------------------------
// Step 4.2: normalising fixed-width Stock fields
// ---------------------------------------------------------------------------------------------

namespace {
Symbol field(std::string_view bytes) {  // exactly 8 bytes, as they arrive on the wire
    Symbol s{};
    for (std::size_t i = 0; i < s.size(); ++i) s[i] = bytes[i];
    return s;
}
}  // namespace

TEST(Symbol, RemovesTrailingPadding) {
    const Symbol aapl = field("AAPL    ");
    const NormalizedSymbol n = normalize_symbol(aapl);
    EXPECT_TRUE(n.ok());
    EXPECT_EQ(n.symbol, "AAPL");
    // The result views its input, so the 8-byte field must outlive it (not a temporary).
    const Symbol one = field("A       ");
    const Symbol full = field("ABCDEFGH");
    EXPECT_EQ(normalize_symbol(one).symbol, "A");
    EXPECT_EQ(normalize_symbol(full).symbol, "ABCDEFGH");  // no padding at all
}

TEST(Symbol, KeepsPunctuationRealSymbolsUse) {
    for (const char* s : {"AGM.A   ", "ABR-A   ", "ACEL+   ", "AAN=    ", "PBI^    ", "AB*     "}) {
        EXPECT_TRUE(normalize_symbol(field(s)).ok()) << s;
    }
}

TEST(Symbol, PaddedAndUnpaddedDoNotCompareEqualWithoutNormalising) {
    // The failure mode the normalisation prevents: a byte-for-byte compare or a hash-map lookup
    // with the raw 8-byte field never matches the user's "AAPL".
    const Symbol raw = field("AAPL    ");
    EXPECT_NE(std::string_view(raw.data(), raw.size()), "AAPL");
    EXPECT_EQ(normalize_symbol(raw).symbol, "AAPL");
}

TEST(Symbol, InvalidFieldsAreReportedExplicitly) {
    EXPECT_EQ(normalize_symbol(field("        ")).status, SymbolStatus::Empty);
    EXPECT_EQ(normalize_symbol(field(" AAPL   ")).status, SymbolStatus::LeadingSpace);
    EXPECT_EQ(normalize_symbol(field("AB  CD  ")).status, SymbolStatus::EmbeddedSpace);
    EXPECT_EQ(normalize_symbol(field(std::string_view("AAPL\0\0\0\0", 8))).status,
              SymbolStatus::InvalidCharacter);  // NUL padding instead of spaces
    EXPECT_EQ(normalize_symbol(field("AA\tPL   ")).status, SymbolStatus::InvalidCharacter);
    EXPECT_EQ(normalize_symbol(field("AAPL\x7f   ")).status, SymbolStatus::InvalidCharacter);
    EXPECT_EQ(normalize_symbol(field("\xC3\x89TF    ")).status, SymbolStatus::InvalidCharacter);
    for (const char* bad : {"        ", " AAPL   ", "AB  CD  "}) {
        const NormalizedSymbol n = normalize_symbol(field(bad));
        EXPECT_FALSE(n.ok());
        EXPECT_TRUE(n.symbol.empty());  // never a half-usable symbol
    }
    EXPECT_STREQ(symbol_status_name(SymbolStatus::Empty), "empty (all spaces)");
}

TEST(Symbol, DirectoryLookupIgnoresPaddingAndRejectsInvalidEntries) {
    SymbolDirectory index;
    Message m;
    auto entry = [&](std::uint16_t locate, std::string_view sym) {
        const Msg msg = stock_directory(locate, sym);
        EXPECT_EQ(decode(Bytes(msg.bytes.data(), msg.bytes.size()), m).status, DecodeStatus::Ok);
        return index.add(std::get<StockDirectory>(m));
    };
    using AR = SymbolDirectory::RegisterResult;
    EXPECT_EQ(entry(13, "AAPL"), AR::Added);
    EXPECT_EQ(entry(14, "AAPL"), AR::SymbolConflict);
    EXPECT_EQ(entry(15, ""), AR::InvalidSymbol);       // all spaces
    EXPECT_EQ(entry(16, " MSFT"), AR::InvalidSymbol);  // leading space
    EXPECT_EQ(index.size(), 1u);
    EXPECT_EQ(index.locate("AAPL"), 13u);
    EXPECT_EQ(index.locate("AAPL    "), 13u);  // padded form finds the same entry
    EXPECT_FALSE(index.locate("").has_value());
}

TEST(Symbol, ReplayersSkipDirectoryEntriesWithInvalidSymbols) {
    SingleStockFilter one("AAPL");
    feed(one, {stock_directory(1, ""), stock_directory(kAapl, "AAPL")});
    EXPECT_EQ(one.invalid_directory_symbols(), 1u);
    EXPECT_EQ(one.locate(), kAapl);

    AllStocksFilter all;
    for (const Msg& msg : {stock_directory(1, ""), stock_directory(2, " BAD"),
                           stock_directory(kAapl, "AAPL"), add_order(1, 9, 'B', 1, "", 100)}) {
        Message d;
        ASSERT_EQ(decode(Bytes(msg.bytes.data(), msg.bytes.size()), d).status, DecodeStatus::Ok);
        all.on_message(d);
    }
    EXPECT_EQ(all.invalid_directory_symbols(), 2u);
    EXPECT_EQ(all.symbol_count(), 1u);
    EXPECT_EQ(all.find(1), nullptr);                    // no book for an unnamed stock...
    EXPECT_EQ(all.unregistered_locate_messages(), 1u);  // ...so its add is counted and skipped
}

// ---------------------------------------------------------------------------------------------
// Step 4.4: resolving the requested ticker from the feed
// ---------------------------------------------------------------------------------------------

TEST(Resolve, TickerListedAfterTheOpenIsStillResolved) {
    // A new issue gets its Stock Directory entry during the day. Without stop_if the replay
    // keeps looking, resolves it when the entry arrives, applies what was held for its locate,
    // then everything after it.
    const auto data = frames({
        stock_directory(kAapl, "AAPL", 1),
        system_event('Q', 2),
        add_order(900, 1, 'B', 100, "NEWCO", 1'000'000, 3),  // before NEWCO's entry: held
        stock_directory(900, "NEWCO", 4),
        add_order(900, 2, 'B', 100, "NEWCO", 1'000'000, 5),
    });
    MemorySource src(Bytes(data.data(), data.size()));
    SingleStockFilter r("NEWCO");
    const ReplayReport rep = replay(src, r, ReplayOptions{});
    EXPECT_FALSE(rep.stopped_early);
    ASSERT_EQ(r.locate(), 900u);
    EXPECT_TRUE(r.book().contains(1));
    EXPECT_TRUE(r.book().contains(2));
    EXPECT_EQ(r.stats().applied_from_pending, 1u);
    EXPECT_EQ(r.other_stock_messages(), 0u);
}

TEST(Resolve, MissingTickerIsOnlyKnownAtTheEndOfTheFeed) {
    const auto data =
        frames({stock_directory(kAapl, "AAPL", 1), system_event('Q', 2),
                add_order(kAapl, 1, 'B', 100, "AAPL", 1'000'000, 3), system_event('C', 4)});
    MemorySource src(Bytes(data.data(), data.size()));
    SingleStockFilter r("ZZZZ");
    const ReplayReport rep = replay(src, r, ReplayOptions{});
    EXPECT_EQ(rep.frames, 4u);  // read to the end: no early verdict
    EXPECT_EQ(rep.final_status, FrameStatus::EndOfStream);
    EXPECT_FALSE(rep.stopped_early);
    EXPECT_FALSE(r.locate().has_value());
}

TEST(Resolve, ResolvedLocateIsCachedAndLaterDirectoryEntriesCannotMoveIt) {
    SingleStockFilter r("AAPL");
    feed(r, {stock_directory(kAapl, "AAPL"), stock_directory(77, "AAPL"),  // conflict: rejected
             add_order(77, 1, 'B', 100, "AAPL", 1'000'000),
             add_order(kAapl, 2, 'B', 100, "AAPL", 1'000'000)});
    EXPECT_EQ(r.locate(), kAapl);
    EXPECT_FALSE(r.book().contains(1));
    EXPECT_TRUE(r.book().contains(2));
}

TEST(Resolve, FeedThatEndsEarlyIsDistinguishableFromAMissingTicker) {
    auto data = frames({stock_directory(kAapl, "AAPL", 1)}, /*end_of_session=*/false);
    data.push_back(0x00);  // half of a length prefix: the file was cut
    MemorySource src(Bytes(data.data(), data.size()));
    SingleStockFilter r("MSFT");
    const ReplayReport rep = replay(src, r, ReplayOptions{});
    EXPECT_EQ(rep.final_status, FrameStatus::TruncatedLength);
    EXPECT_FALSE(r.locate().has_value());
}

// ---------------------------------------------------------------------------------------------
// Step 4.5: filtering market events
// ---------------------------------------------------------------------------------------------

namespace {
Msg trading_action(std::uint16_t locate, std::string_view symbol, char state,
                   std::string_view reason, std::uint64_t ts) {
    return Msg().header('H', locate, ts).alpha(symbol, 8).ch(state).ch(' ').alpha(reason, 4);
}
}  // namespace

TEST(Filter, TradingActionDecodesAndRejectsUnknownStates) {
    const Msg m = trading_action(kAapl, "AAPL", 'H', "T1", 9);
    ASSERT_EQ(m.bytes.size(), 25u);
    Message d;
    ASSERT_EQ(decode(Bytes(m.bytes.data(), m.bytes.size()), d).status, DecodeStatus::Ok);
    const auto& t = std::get<StockTradingAction>(d);
    EXPECT_EQ(t.header.stock_locate, kAapl);
    EXPECT_EQ(trim_symbol(t.stock), "AAPL");
    EXPECT_EQ(t.trading_state, 'H');
    EXPECT_EQ(std::string(t.reason.begin(), t.reason.end()), "T1  ");

    const Msg bad = trading_action(kAapl, "AAPL", 'Z', "", 9);
    EXPECT_EQ(decode(Bytes(bad.bytes.data(), bad.bytes.size()), d).status, DecodeStatus::Malformed);
}

TEST(Filter, TradingStateFollowsTheSelectedStockOnly) {
    SingleStockFilter r = aapl();
    feed(r, {trading_action(kAapl, "AAPL", 'T', "", 1),    // start of day: not a resume
             trading_action(kMsft, "MSFT", 'H', "T1", 2),  // other stock's halt: ignored
             trading_action(kAapl, "AAPL", 'H', "T1", 3),
             add_order(kAapl, 1, 'B', 100, "AAPL", 1'000'000, 4),  // orders may arrive in a halt
             trading_action(kAapl, "AAPL", 'Q', "", 5), trading_action(kAapl, "AAPL", 'T', "", 6)});
    const ReplayStats& s = r.stats();
    EXPECT_EQ(s.trading_actions, 4u);
    EXPECT_EQ(s.halts, 1u);
    EXPECT_EQ(s.quotation_only, 1u);
    EXPECT_EQ(s.resumes, 1u);
    EXPECT_EQ(r.trading_state(), 'T');
    EXPECT_EQ(r.other_stock_messages(), 1u);
    EXPECT_TRUE(r.book().contains(1));
}

TEST(Filter, ExecutionDuringAHaltIsFlagged) {
    SingleStockFilter r = aapl();
    feed(r, {add_order(kAapl, 1, 'B', 100, "AAPL", 1'000'000, 1),
             trading_action(kAapl, "AAPL", 'H', "T1", 2), executed(kAapl, 1, 10, 3)});
    EXPECT_EQ(r.stats().executions_while_halted, 1u);
    EXPECT_EQ(r.book().find(1)->quantity, 90u);  // still applied: ITCH says it happened
}

TEST(Filter, SystemEventsAreKeptWhateverStockIsSelected) {
    const auto data = frames({system_event('O', 1), system_event('S', 2),
                              stock_directory(kMsft, "MSFT", 3), system_event('Q', 4),
                              system_event('M', 5), system_event('E', 6), system_event('C', 7)});
    MemorySource src(Bytes(data.data(), data.size()));
    SingleStockFilter r("AAPL");  // not even in this feed
    replay(src, r, ReplayOptions{});
    const auto& ev = r.feed().system_events();
    ASSERT_EQ(ev.size(), 6u);
    EXPECT_EQ(ev[0].code, 'O');
    EXPECT_EQ(ev[2].code, 'Q');
    EXPECT_EQ(ev[2].timestamp_ns, 4u);
    EXPECT_EQ(ev[5].code, 'C');
    EXPECT_EQ(r.phase(), MarketPhase::PostMarket);
    EXPECT_EQ(r.other_stock_messages(), 0u);  // locate 0 is never "another stock"
}

TEST(Filter, HeldMessagesKeepTheirOrderAndPhase) {
    // Add, partial execute, replace: all before AAPL's entry. Applied in order they rebuild the
    // same book as if the entry had come first; out of order they would be unknown refs.
    SingleStockFilter r("AAPL");
    feed(r, {system_event('Q', 1), add_order(kAapl, 1, 'S', 100, "AAPL", 1'000'000, 2),
             executed(kAapl, 1, 30, 3), replace(kAapl, 1, 2, 50, 1'000'100, 4),
             add_order(kAapl, 3, 'B', 10, "AAPL", 1'000'200, 5)});  // crosses ask 1,000,100
    EXPECT_EQ(r.pending().held(), 4u);
    feed(r, {stock_directory(kAapl, "AAPL", 6)});
    EXPECT_EQ(r.stats().problems(), 0u);
    EXPECT_EQ(r.stats().applied_from_pending, 4u);
    EXPECT_EQ(r.book().find(2)->quantity, 50u);
    EXPECT_EQ(r.stats().executed_shares_e, 30u);
    // The cross is labelled with the phase the message arrived in (regular hours).
    EXPECT_EQ(r.stats().crossed[static_cast<int>(MarketPhase::RegularHours)], 1u);
}

TEST(Filter, HeldMessagesForOtherStocksAreDiscardedWhenTheyResolve) {
    SingleStockFilter r("AAPL");
    feed(r, {add_order(kMsft, 1, 'B', 100, "MSFT", 1'000'000), add_order(500, 2, 'B', 1, "X", 1),
             stock_directory(kMsft, "MSFT")});  // MSFT resolves: its held add is not ours
    EXPECT_EQ(r.pending_discarded(), 1u);
    EXPECT_EQ(r.pending().held(), 1u);
    feed(r, {stock_directory(kAapl, "AAPL")});  // AAPL resolves: everything else is dropped
    EXPECT_EQ(r.pending_discarded(), 2u);
    EXPECT_EQ(r.pending().held(), 0u);
    EXPECT_EQ(r.book().order_count(), 0u);
}

TEST(Filter, PendingCapacityOverflowIsCounted) {
    SingleStockFilter r("AAPL", /*pending_capacity=*/2);
    feed(r, {add_order(kAapl, 1, 'B', 1, "AAPL", 100), add_order(kAapl, 2, 'B', 1, "AAPL", 100),
             add_order(kAapl, 3, 'B', 1, "AAPL", 100)});
    EXPECT_EQ(r.pending().held(), 2u);
    EXPECT_EQ(r.pending().overflow(), 1u);
}

// ---------------------------------------------------------------------------------------------
// The replay driver: timed snapshots, error reporting and strict mode (used by ob_itch_replay)
// ---------------------------------------------------------------------------------------------
namespace {

// A frame whose type is known but that is too short (an Add Order cut to 20 of 36 bytes).
Msg malformed_add() {
    Msg m = add_order(kAapl, 77, 'B', 100, "AAPL", 1'000'000);
    m.bytes.resize(20);
    return m;
}

ReplayReport run_driver(StockFilter& sink, const std::vector<Msg>& msgs, const ReplayOptions& opt) {
    const auto data = frames(msgs);
    MemorySource src(Bytes(data.data(), data.size()), 7);
    return replay(src, sink, opt);
}

constexpr std::uint64_t kSec = 1'000'000'000;

}  // namespace

TEST(ReplayDriver, ParsesTimesOfDay) {
    EXPECT_EQ(parse_time_of_day("09:30"), 34'200 * kSec);
    EXPECT_EQ(parse_time_of_day("9:30"), 34'200 * kSec);
    EXPECT_EQ(parse_time_of_day("16:00:00"), 57'600 * kSec);
    EXPECT_EQ(parse_time_of_day("12:00:00.5"), 43'200 * kSec + 500'000'000);
    EXPECT_EQ(parse_time_of_day("00:00:00.000000001"), 1u);
    EXPECT_EQ(parse_time_of_day("24:00"), 86'400 * kSec);
    for (const char* bad :
         {"", "9", "930", "09:3", "09:60", "24:00:01", "25:00", "09:30:60", "09:30:00.",
          "09:30:00.1234567890", "ab:cd", "09:30x", " 09:30", "09:30:00,5", "-1:00"}) {
        EXPECT_FALSE(parse_time_of_day(bad).has_value()) << bad;
    }
    EXPECT_EQ(format_time_of_day(34'200 * kSec + 1), "09:30:00.000000001");
}

TEST(ReplayDriver, SnapshotTimesSeeEveryMessageUpToThatTime) {
    SingleStockFilter sink("AAPL");
    std::vector<std::size_t> orders;
    std::vector<std::uint64_t> at;
    ReplayOptions opt;
    opt.snapshot_times_ns = {150, 200, 250, 1'000};
    opt.on_snapshot_time = [&](std::uint64_t t) {
        at.push_back(t);
        orders.push_back(sink.book().order_count());
    };
    const ReplayReport rep = run_driver(
        sink,
        {stock_directory(kAapl, "AAPL", 50), add_order(kAapl, 1, 'B', 100, "AAPL", 1'000'000, 100),
         add_order(kAapl, 2, 'B', 100, "AAPL", 1'000'000, 200), del(kAapl, 1, 300)},
        opt);
    EXPECT_TRUE(rep.complete());
    EXPECT_EQ(at, (std::vector<std::uint64_t>{150, 200, 250, 1'000}));
    // 150: after #1 only. 200: a message stamped exactly 200 is included. 1000: after the last
    // message, taken at the end because the whole feed was read.
    EXPECT_EQ(orders, (std::vector<std::size_t>{1, 2, 2, 1}));
    EXPECT_EQ(rep.snapshots_taken, 4u);
    EXPECT_EQ(rep.snapshots_missed, 0u);
}

TEST(ReplayDriver, SnapshotTimesAfterAnIncompleteReplayAreMissed) {
    SingleStockFilter sink("AAPL");
    ReplayOptions opt;
    opt.max_frames = 2;
    opt.snapshot_times_ns = {75, 1'000};
    std::vector<std::uint64_t> at;
    opt.on_snapshot_time = [&](std::uint64_t t) { at.push_back(t); };
    const ReplayReport rep =
        run_driver(sink,
                   {stock_directory(kAapl, "AAPL", 50),
                    add_order(kAapl, 1, 'B', 100, "AAPL", 1'000'000, 100), del(kAapl, 1, 300)},
                   opt);
    EXPECT_FALSE(rep.complete());
    // 75 was passed by the message at 100; 1000 was never reached and the feed was not read to
    // the end, so the book at 1000 is unknown: it is reported missing, not taken.
    EXPECT_EQ(at, (std::vector<std::uint64_t>{75}));
    EXPECT_EQ(rep.snapshots_missed, 1u);
}

TEST(ReplayDriver, DecodeErrorsAreReportedAndSkipped) {
    SingleStockFilter sink("AAPL");
    std::vector<DecodeIssue> issues;
    ReplayOptions opt;
    opt.on_decode_error = [&](const DecodeIssue& d) { issues.push_back(d); };
    Msg unknown_type = Msg().header('Z', kAapl, 3).u64(1);
    const ReplayReport rep =
        run_driver(sink,
                   {stock_directory(kAapl, "AAPL"), malformed_add(),
                    add_order(kAapl, 1, 'B', 100, "AAPL", 1'000'000), unknown_type},
                   opt);
    EXPECT_EQ(rep.decode_errors, 2u);
    ASSERT_EQ(issues.size(), 2u);
    EXPECT_EQ(issues[0].frame, 2u);
    EXPECT_EQ(issues[0].type, 'A');
    EXPECT_EQ(issues[0].length, 20u);
    EXPECT_EQ(issues[0].status, DecodeStatus::Truncated);
    EXPECT_EQ(issues[1].frame, 4u);
    EXPECT_EQ(issues[1].status, DecodeStatus::Unsupported);
    EXPECT_TRUE(sink.book().contains(1));  // the replay carried on past the bad frame
    EXPECT_TRUE(rep.complete());
}

TEST(ReplayDriver, StrictStopsAtTheFirstDecodeError) {
    SingleStockFilter sink("AAPL");
    ReplayOptions opt;
    opt.stop_on_error = true;
    const ReplayReport rep = run_driver(sink,
                                        {stock_directory(kAapl, "AAPL"), malformed_add(),
                                         add_order(kAapl, 1, 'B', 100, "AAPL", 1'000'000)},
                                        opt);
    EXPECT_TRUE(rep.stopped_on_error);
    EXPECT_FALSE(rep.complete());
    EXPECT_EQ(rep.frames, 2u);
    EXPECT_NE(rep.stop_reason.find("frame 2"), std::string::npos) << rep.stop_reason;
    EXPECT_FALSE(sink.book().contains(1));  // nothing after the bad frame was applied
}

TEST(ReplayDriver, ReplayProblemsAreReportedAndStrictStopsAtTheFirst) {
    const std::vector<Msg> msgs = {stock_directory(kAapl, "AAPL"),
                                   add_order(kAapl, 1, 'B', 100, "AAPL", 1'000'000),
                                   del(kAapl, 99, 40),       // unknown ref
                                   executed(kAapl, 1, 500),  // more than remain
                                   add_order(kAapl, 2, 'S', 100, "AAPL", 1'010'000)};
    {
        SingleStockFilter sink("AAPL");
        std::vector<BookProblem> seen;
        std::vector<std::string> symbols;
        sink.problem_listener = [&](const BookProblem& p) {
            seen.push_back(p);
            symbols.emplace_back(p.symbol);
        };
        const ReplayReport rep = run_driver(sink, msgs, ReplayOptions{});
        EXPECT_TRUE(rep.complete());
        EXPECT_EQ(rep.replay_problems, 2u);
        ASSERT_EQ(seen.size(), 2u);
        EXPECT_EQ(seen[0].kind, ReplayProblem::UnknownRef);
        EXPECT_EQ(seen[0].type, 'D');
        EXPECT_EQ(seen[0].order_ref, 99u);
        EXPECT_EQ(seen[0].timestamp_ns, 40u);
        EXPECT_EQ(seen[0].stock_locate, kAapl);
        EXPECT_EQ(symbols[0], "AAPL");
        EXPECT_EQ(seen[1].kind, ReplayProblem::OverReduction);
        EXPECT_EQ(seen[1].type, 'E');
        EXPECT_TRUE(sink.book().contains(2));
    }
    {
        SingleStockFilter sink("AAPL");
        ReplayOptions opt;
        opt.stop_on_error = true;
        const ReplayReport rep = run_driver(sink, msgs, opt);
        EXPECT_TRUE(rep.stopped_on_error);
        EXPECT_EQ(rep.frames, 3u);
        EXPECT_EQ(rep.replay_problems, 1u);
        EXPECT_FALSE(sink.book().contains(2));
    }
}

TEST(ReplayDriver, AllStocksFilterCountsProblemsOverEveryBook) {
    AllStocksFilter sink;
    std::vector<std::string> symbols;
    sink.problem_listener = [&](const BookProblem& p) { symbols.emplace_back(p.symbol); };
    const ReplayReport rep = run_driver(
        sink,
        {stock_directory(kAapl, "AAPL"), stock_directory(kMsft, "MSFT"), del(kMsft, 5),
         add_order(kAapl, 1, 'B', 100, "AAPL", 1'000'000), cancel(kAapl, 1, 0), del(kAapl, 6)},
        ReplayOptions{});
    EXPECT_EQ(rep.replay_problems, 3u);
    EXPECT_EQ(sink.problem_count(), 3u);
    EXPECT_EQ(symbols, (std::vector<std::string>{"MSFT", "AAPL", "AAPL"}));
    sink.reset();
    EXPECT_EQ(sink.problem_count(), 0u);
}

TEST(ReplayDriver, StrictOnACleanFeedChangesNothing) {
    const std::vector<Msg> msgs = {stock_directory(kAapl, "AAPL"),
                                   add_order(kAapl, 1, 'B', 100, "AAPL", 1'000'000),
                                   executed(kAapl, 1, 40), cancel(kAapl, 1, 10)};
    SingleStockFilter lenient("AAPL"), strict("AAPL");
    ReplayOptions opt;
    opt.check_every = 1;
    const ReplayReport a = run_driver(lenient, msgs, opt);
    opt.stop_on_error = true;
    const ReplayReport b = run_driver(strict, msgs, opt);
    EXPECT_TRUE(b.complete());
    EXPECT_FALSE(b.stopped_on_error);
    EXPECT_EQ(a.applied_messages, b.applied_messages);
    EXPECT_EQ(strict.book().find(1)->quantity, 50u);
}

// ---------------------------------------------------------------------------------------------
// Replay statistics (step 8): decoded vs stock-specific messages vs book modifications
// ---------------------------------------------------------------------------------------------
TEST(ReplayStatistics, SeparatesDecodedStockAndModifyingMessages) {
    const std::vector<Msg> msgs = {
        system_event('O', 1),
        stock_directory(kMsft, "MSFT"),
        stock_directory(kAapl, "AAPL"),
        add_order(kAapl, 1, 'B', 100, "AAPL", 1'000'000, 10),  // modifies
        add_order(kAapl, 2, 'S', 100, "AAPL", 1'010'000, 11),  // modifies (peak 2)
        add_order(kMsft, 3, 'B', 100, "MSFT", 1'000'000, 12),  // other stock
        executed(kAapl, 1, 40, 13),                            // modifies
        cancel(kAapl, 1, 10, 14),                              // modifies
        cancel(kAapl, 99, 10, 15),                             // unknown ref: no change
        del(kAapl, 2, 16),                                     // modifies
        replace(kAapl, 1, 5, 30, 1'000'100, 17),               // modifies
        system_event('Q', 18),
        del(kAapl, 5, 19),  // modifies: book empty
    };
    SingleStockFilter sink("AAPL");
    const ReplayReport rep = run_driver(sink, msgs, ReplayOptions{});
    const ReplayStats& s = sink.stats();
    const std::uint64_t decoded = rep.frames - rep.decode_errors;
    std::uint64_t aapl = 0;
    for (const auto c : s.messages) aapl += c;

    EXPECT_EQ(decoded, 13u);
    EXPECT_EQ(sink.market_wide_messages(), 4u);  // O, two R, Q
    EXPECT_EQ(sink.other_stock_messages(), 1u);
    EXPECT_EQ(aapl, 8u);
    EXPECT_EQ(sink.market_wide_messages() + sink.other_stock_messages() + aapl, decoded);
    EXPECT_EQ(s.book_modifications, 7u);  // every AAPL message but the unknown-ref cancel
    EXPECT_EQ(s.added_orders, 2u);
    EXPECT_EQ(s.executions, 1u);
    EXPECT_EQ(s.partial_cancels, 1u);
    EXPECT_EQ(s.deleted_orders, 2u);
    EXPECT_EQ(s.replaced_orders, 1u);
    EXPECT_EQ(s.unknown_ref, 1u);
    EXPECT_EQ(s.peak_orders, 2u);
    EXPECT_EQ(s.peak_orders_ns, 11u);  // first reached by the second add
    EXPECT_EQ(sink.book().order_count(), 0u);
}

TEST(ReplayStatistics, AllStocksFilterTracksLiveOrdersOverEveryBook) {
    AllStocksFilter sink;
    const ReplayReport rep =
        run_driver(sink,
                   {stock_directory(kAapl, "AAPL"), stock_directory(kMsft, "MSFT"),
                    add_order(kAapl, 1, 'B', 100, "AAPL", 1'000'000, 10),
                    add_order(kMsft, 2, 'B', 100, "MSFT", 1'000'000, 11),
                    add_order(kMsft, 3, 'S', 100, "MSFT", 1'100'000, 12), del(kAapl, 1, 13),
                    system_event('Q', 14), add_order(kAapl, 4, 'B', 100, "AAPL", 1'000'000, 15)},
                   ReplayOptions{});
    EXPECT_EQ(sink.peak_live_orders(), 3u);
    EXPECT_EQ(sink.peak_live_orders_ns(), 12u);
    EXPECT_EQ(sink.live_orders(), 3u);  // the peak was matched again, not exceeded
    EXPECT_EQ(sink.market_wide_messages(), 3u);
    EXPECT_EQ(rep.frames, 8u);
    sink.reset();
    EXPECT_EQ(sink.peak_live_orders(), 0u);
    EXPECT_EQ(sink.market_wide_messages(), 0u);
}
