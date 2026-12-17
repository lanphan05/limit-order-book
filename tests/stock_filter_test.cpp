// Step 4.7: stock filtering, end to end.
//
// Every test builds real ITCH 5.0 bytes (tests/itch_fixtures.hpp) and runs them through the
// whole pipeline: FrameReader -> decode() -> SymbolDirectory / Stock Filter -> ReplayEngine ->
// OrderBook. Locates are deliberately NOT the real ones (AAPL 42, NVDA 87 here; 13 and 5,708
// in the 30 Dec 2019 file), so nothing can pass by assuming a fixed value.

#include "orderbook/stock_filter.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <random>
#include <string>
#include <vector>

#include "itch_fixtures.hpp"
#include "orderbook/itch.hpp"
#include "orderbook/itch_replay.hpp"
#include "orderbook/itch_stream.hpp"
#include "orderbook/symbol_directory.hpp"

using namespace ob::itch;
using namespace itch_fixtures;
using ob::OrderBook;
using ob::Side;

namespace {

constexpr std::uint16_t kAapl = 42;
constexpr std::uint16_t kNvda = 87;

// Runs `msgs` through the full pipeline into `filter`.
ReplayReport run(StockFilter& filter, const std::vector<Msg>& msgs, ReplayOptions opt = {}) {
    const auto bytes = frames(msgs);
    MemorySource src(Bytes(bytes.data(), bytes.size()), /*max_chunk=*/5);  // split frames too
    opt.check_every = 1;  // full OrderBook audit after every applied message
    return replay(src, filter, opt);
}

// Everything observable about a book, to compare before and after a message.
struct BookState {
    std::size_t orders;
    std::vector<OrderBook::LevelSummary> bids, asks;
    bool operator==(const BookState& o) const {
        auto same = [](const auto& a, const auto& b) {
            if (a.size() != b.size()) return false;
            for (std::size_t i = 0; i < a.size(); ++i) {
                if (a[i].price != b[i].price || a[i].quantity != b[i].quantity ||
                    a[i].orders != b[i].orders) {
                    return false;
                }
            }
            return true;
        };
        return orders == o.orders && same(bids, o.bids) && same(asks, o.asks);
    }
};

BookState state_of(const OrderBook& b) {
    return {b.order_count(), b.depth(Side::Buy, 1000), b.depth(Side::Sell, 1000)};
}

Message decoded(const Msg& m) {
    Message out;
    EXPECT_EQ(decode(Bytes(m.bytes.data(), m.bytes.size()), out).status, DecodeStatus::Ok);
    return out;
}

// The scenario from step 4.7.
std::vector<Msg> scenario() {
    return {
        stock_directory(kAapl, "AAPL", 1),                       // R: AAPL -> 42
        stock_directory(kNvda, "NVDA", 2),                       // R: NVDA -> 87
        add_order(kAapl, 1001, 'B', 100, "AAPL", 2'915'200, 3),  // A: AAPL #1001, 100 sh
        add_order(kNvda, 1002, 'S', 500, "NVDA", 2'391'500, 4),  // A: NVDA #1002, 500 sh
        executed(kAapl, 1001, 30, 5),                            // E: 30 from #1001
        cancel(kNvda, 1002, 50, 6),                              // X: 50 from #1002
    };
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// The step 4.7 scenario
// ---------------------------------------------------------------------------------------------

TEST(StockFilter, AaplReplayKeepsOnlyAaplState) {
    SingleStockFilter aapl("AAPL");
    const ReplayReport rep = run(aapl, scenario());

    ASSERT_EQ(aapl.locate(), kAapl);           // resolved from the R message, not assumed
    EXPECT_EQ(aapl.book().order_count(), 1u);  // exactly one live order
    const ob::Order* o = aapl.book().find(1001);
    ASSERT_NE(o, nullptr);
    EXPECT_EQ(o->quantity, 70u);  // 100 - 30
    EXPECT_EQ(o->side, Side::Buy);
    EXPECT_EQ(o->price, 2'915'200);
    EXPECT_FALSE(aapl.book().contains(1002));  // NVDA's order is not in the AAPL book
    EXPECT_EQ(aapl.book().best_bid(), 2'915'200);
    EXPECT_FALSE(aapl.book().best_ask().has_value());  // NVDA's sell never landed here

    EXPECT_EQ(rep.applied_messages, 2u);         // A and E for AAPL
    EXPECT_EQ(aapl.other_stock_messages(), 2u);  // A and X for NVDA, skipped
    EXPECT_EQ(aapl.stats().problems(), 0u);      // NVDA's X did not show up as an unknown ref
    EXPECT_EQ(rep.invariant_failures, 0u);
}

TEST(StockFilter, NvdaEventsNeverModifyTheAaplBook) {
    // Feed one message at a time and compare the AAPL book before and after every NVDA event.
    SingleStockFilter aapl("AAPL");
    int executions = 0;
    aapl.execution_listener = [&](const Execution& e) {
        EXPECT_EQ(e.stock_locate, kAapl);
        ++executions;
    };
    for (const Msg& m : scenario()) {
        const Message msg = decoded(m);
        const BookState before = state_of(aapl.book());
        const ReplayStats stats_before = aapl.stats();
        aapl.on_message(msg);
        if (message_header(msg)->stock_locate == kNvda) {
            EXPECT_TRUE(state_of(aapl.book()) == before) << "NVDA " << message_header(msg)->type;
            EXPECT_EQ(aapl.stats().problems(), stats_before.problems());
        }
    }
    EXPECT_EQ(executions, 1);  // only AAPL's E
}

TEST(StockFilter, NvdaReplayOfTheSameFeedIsTheMirrorImage) {
    SingleStockFilter nvda("NVDA");
    run(nvda, scenario());
    ASSERT_EQ(nvda.locate(), kNvda);
    EXPECT_EQ(nvda.book().order_count(), 1u);
    EXPECT_EQ(nvda.book().find(1002)->quantity, 450u);  // 500 - 50
    EXPECT_FALSE(nvda.book().contains(1001));
}

TEST(StockFilter, AllStocksFilterGivesEachStockItsOwnBook) {
    AllStocksFilter all;
    run(all, scenario());
    ASSERT_NE(all.find("AAPL"), nullptr);
    ASSERT_NE(all.find("NVDA"), nullptr);
    EXPECT_EQ(all.find("AAPL")->book().find(1001)->quantity, 70u);
    EXPECT_FALSE(all.find("AAPL")->book().contains(1002));
    EXPECT_EQ(all.find("NVDA")->book().find(1002)->quantity, 450u);
    EXPECT_FALSE(all.find("NVDA")->book().contains(1001));
    EXPECT_EQ(all.find(kAapl), all.find("AAPL"));
}

// ---------------------------------------------------------------------------------------------
// Padded symbols
// ---------------------------------------------------------------------------------------------

TEST(StockFilter, PaddedSymbolsOnTheWireAndFromTheUser) {
    // The fixtures pad every Stock field to 8 bytes ("AAPL    "), as the feed does.
    const Msg r = stock_directory(kAapl, "AAPL");
    EXPECT_EQ(std::string(r.bytes.begin() + 11, r.bytes.begin() + 19), "AAPL    ");

    // The user types it padded and in lower case.
    const auto ticker = normalize_ticker("  aapl   ");
    ASSERT_TRUE(ticker.has_value());
    SingleStockFilter aapl(*ticker);
    run(aapl, scenario());
    EXPECT_EQ(aapl.locate(), kAapl);
    EXPECT_EQ(aapl.book().find(1001)->quantity, 70u);

    // Directory lookups ignore padding on either side.
    EXPECT_EQ(aapl.directory().locate("AAPL    "), kAapl);
    EXPECT_EQ(aapl.directory().symbol(kAapl), "AAPL");  // stored without padding
    EXPECT_EQ(aapl.stats().symbol_mismatch, 0u);        // padded A Stock field matched too
}

TEST(StockFilter, ShortAndFullWidthSymbols) {
    SingleStockFilter f("F");            // 1 character, 7 bytes of padding
    SingleStockFilter full("ABCDEFGH");  // 8 characters, no padding
    for (StockFilter* s : std::vector<StockFilter*>{&f, &full}) {
        run(*s, {stock_directory(1, "F"), stock_directory(2, "ABCDEFGH"),
                 add_order(1, 1, 'B', 10, "F", 100), add_order(2, 2, 'B', 10, "ABCDEFGH", 100)});
    }
    EXPECT_TRUE(f.book().contains(1));
    EXPECT_FALSE(f.book().contains(2));
    EXPECT_TRUE(full.book().contains(2));
    EXPECT_FALSE(full.book().contains(1));
}

// ---------------------------------------------------------------------------------------------
// Unknown tickers and missing directory information
// ---------------------------------------------------------------------------------------------

TEST(StockFilter, UnknownTickerResolvesToNothingAndTouchesNothing) {
    SingleStockFilter msft("MSFT");
    const ReplayReport rep = run(msft, scenario());
    EXPECT_FALSE(msft.locate().has_value());
    EXPECT_EQ(msft.book().order_count(), 0u);
    EXPECT_EQ(rep.applied_messages, 0u);
    EXPECT_EQ(rep.final_status, FrameStatus::EndOfStream);  // read to the end before deciding
    EXPECT_FALSE(rep.stopped_early);
    EXPECT_EQ(msft.directory().size(), 2u);
}

TEST(StockFilter, InvalidTickerIsRejectedBeforeReplay) {
    EXPECT_FALSE(normalize_ticker("").has_value());
    EXPECT_FALSE(normalize_ticker("TOOLONGSYM").has_value());
    EXPECT_FALSE(normalize_ticker("AA PL").has_value());
}

TEST(StockFilter, OrdersWithNoDirectoryEntryAreHeldNotApplied) {
    // Locate 300 never gets an R. Its messages must not land in any book, and they are not
    // silently lost either: they stay held and are reported.
    std::vector<Msg> msgs = scenario();
    msgs.push_back(add_order(300, 2001, 'B', 10, "ZZZZ", 100, 7));
    msgs.push_back(executed(300, 2001, 5, 8));

    SingleStockFilter aapl("AAPL");
    run(aapl, msgs);
    EXPECT_EQ(aapl.book().order_count(), 1u);    // still only #1001
    EXPECT_EQ(aapl.other_stock_messages(), 4u);  // resolved: locate 300 is not AAPL

    AllStocksFilter all;
    run(all, msgs);
    EXPECT_EQ(all.unregistered_locate_messages(), 2u);
    EXPECT_EQ(all.pending().held(), 2u);  // reported, not lost, not applied
    EXPECT_EQ(all.find(300), nullptr);
    EXPECT_EQ(all.symbol_count(), 2u);
}

TEST(StockFilter, DirectoryArrivingLateStillRebuildsTheBook) {
    // AAPL's events come before its R. They are held, then applied in order on resolution.
    SingleStockFilter aapl("AAPL");
    run(aapl,
        {stock_directory(kNvda, "NVDA", 1), add_order(kAapl, 1001, 'B', 100, "AAPL", 2'915'200, 2),
         add_order(kNvda, 1002, 'S', 500, "NVDA", 2'391'500, 3), executed(kAapl, 1001, 30, 4),
         stock_directory(kAapl, "AAPL", 5)});
    EXPECT_EQ(aapl.book().find(1001)->quantity, 70u);
    EXPECT_EQ(aapl.stats().applied_from_pending, 2u);
    EXPECT_EQ(aapl.stats().problems(), 0u);
    EXPECT_FALSE(aapl.book().contains(1002));
}

// ---------------------------------------------------------------------------------------------
// Duplicate and conflicting directory entries
// ---------------------------------------------------------------------------------------------

TEST(StockFilter, DuplicateDirectoryEntryIsHarmless) {
    std::vector<Msg> msgs = scenario();
    msgs.insert(msgs.begin() + 2, stock_directory(kAapl, "AAPL", 2));  // same R again
    SingleStockFilter aapl("AAPL");
    run(aapl, msgs);
    EXPECT_EQ(aapl.feed().directory_results(SymbolDirectory::RegisterResult::AlreadyRegistered),
              1u);
    EXPECT_EQ(aapl.locate(), kAapl);
    EXPECT_EQ(aapl.book().find(1001)->quantity, 70u);

    AllStocksFilter all;
    run(all, msgs);
    EXPECT_EQ(all.symbol_count(), 2u);  // no second AAPL book
    EXPECT_EQ(all.find("AAPL")->book().find(1001)->quantity, 70u);
}

TEST(StockFilter, ConflictingMappingsAreRejectedAndFirstMappingWins) {
    const std::vector<Msg> msgs = {
        stock_directory(kAapl, "AAPL", 1),
        stock_directory(43, "AAPL", 2),     // AAPL claims a second locate: SymbolConflict
        stock_directory(kAapl, "NVDA", 3),  // NVDA claims AAPL's locate: LocateConflict
        add_order(kAapl, 1001, 'B', 100, "AAPL", 2'915'200, 4),
        add_order(43, 1003, 'B', 100, "AAPL", 2'915'200, 5),  // the rejected AAPL locate
    };
    using R = SymbolDirectory::RegisterResult;

    SingleStockFilter aapl("AAPL");
    run(aapl, msgs);
    EXPECT_EQ(aapl.locate(), kAapl);
    EXPECT_EQ(aapl.feed().directory_results(R::SymbolConflict), 1u);
    EXPECT_EQ(aapl.feed().directory_results(R::LocateConflict), 1u);
    EXPECT_TRUE(aapl.book().contains(1001));
    EXPECT_FALSE(aapl.book().contains(1003));  // locate 43 was never AAPL's
    EXPECT_EQ(aapl.directory().symbol(kAapl), "AAPL");

    SingleStockFilter nvda("NVDA");
    run(nvda, msgs);
    EXPECT_FALSE(nvda.locate().has_value());   // its only entry conflicted: never resolved
    EXPECT_EQ(nvda.book().order_count(), 0u);  // and AAPL's order did not leak in

    AllStocksFilter all;
    run(all, msgs);
    EXPECT_EQ(all.symbol_count(), 1u);
    EXPECT_EQ(all.find("NVDA"), nullptr);
    EXPECT_EQ(all.find(43), nullptr);
}

// ---------------------------------------------------------------------------------------------
// Locate reassignment across separate replay sessions (trading days)
// ---------------------------------------------------------------------------------------------

TEST(StockFilter, LocatesAreReResolvedForEachReplaySession) {
    // Day 1: AAPL 42, NVDA 87. Day 2: the codes are swapped.
    const std::vector<Msg> day1 = scenario();
    const std::vector<Msg> day2 = {
        stock_directory(kNvda, "AAPL", 1),
        stock_directory(kAapl, "NVDA", 2),
        add_order(kNvda, 5001, 'S', 200, "AAPL", 2'920'000, 3),
        add_order(kAapl, 5002, 'B', 300, "NVDA", 2'390'000, 4),
    };
    SingleStockFilter aapl("AAPL");
    run(aapl, day1);
    ASSERT_EQ(aapl.locate(), kAapl);
    ASSERT_TRUE(aapl.book().contains(1001));

    run(aapl, day2);                           // same filter object, new session
    EXPECT_EQ(aapl.locate(), kNvda);           // AAPL is 87 today
    EXPECT_FALSE(aapl.book().contains(1001));  // yesterday's book is gone
    EXPECT_TRUE(aapl.book().contains(5001));
    EXPECT_FALSE(aapl.book().contains(5002));  // 42 is NVDA today
    EXPECT_EQ(aapl.directory().symbol(kAapl), "NVDA");
    EXPECT_EQ(aapl.stats().problems(), 0u);

    AllStocksFilter all;
    run(all, day1);
    run(all, day2);
    EXPECT_EQ(all.find("AAPL")->locate(), kNvda);
    EXPECT_EQ(all.find("NVDA")->locate(), kAapl);
    EXPECT_EQ(all.find("AAPL")->book().order_count(), 1u);
    EXPECT_TRUE(all.find("AAPL")->book().contains(5001));
}

// ---------------------------------------------------------------------------------------------
// Interleaved events from several securities
// ---------------------------------------------------------------------------------------------

TEST(StockFilter, InterleavedStreamMatchesEachStockReplayedAlone) {
    // A deterministic random stream for 3 stocks, every event interleaved with the others.
    // Replaying one ticker from the mixed stream must give exactly the book that the same
    // ticker's events give on their own, and the all-stocks filter must agree with both.
    struct Stock {
        std::uint16_t locate;
        const char* symbol;
        std::vector<std::uint64_t> live;
    };
    std::vector<Stock> stocks = {{kAapl, "AAPL", {}}, {kNvda, "NVDA", {}}, {150, "MSFT", {}}};
    std::vector<Msg> mixed;
    std::vector<std::vector<Msg>> alone(stocks.size());
    for (std::size_t i = 0; i < stocks.size(); ++i) {
        mixed.push_back(stock_directory(stocks[i].locate, stocks[i].symbol));
        alone[i].push_back(stock_directory(stocks[i].locate, stocks[i].symbol));
    }
    std::mt19937_64 rng(4242);
    std::uint64_t next_ref = 1;
    for (std::uint64_t n = 0; n < 3000; ++n) {
        const std::size_t i = rng() % stocks.size();
        Stock& s = stocks[i];
        Msg m;
        if (s.live.empty() || rng() % 3 == 0) {
            const std::uint64_t ref = next_ref++;  // refs are unique across stocks, as in ITCH
            const char side = rng() % 2 ? 'B' : 'S';
            const std::uint32_t px = 1'000'000 + static_cast<std::uint32_t>(rng() % 50) * 100 +
                                     (side == 'B' ? 0 : 10'000);
            m = add_order(s.locate, ref, side, 100, s.symbol, px, n);
            s.live.push_back(ref);
        } else {
            const std::size_t k = rng() % s.live.size();
            const std::uint64_t ref = s.live[k];
            switch (rng() % 3) {
                case 0:  // delete
                    m = del(s.locate, ref, n);
                    s.live.erase(s.live.begin() + static_cast<std::ptrdiff_t>(k));
                    break;
                case 1:  // replace with a new ref
                    m = replace(s.locate, ref, next_ref, 100, 1'000'000, n);
                    s.live[k] = next_ref++;
                    break;
                default:  // execute part, never the whole order, so it stays live
                    m = executed(s.locate, ref, 1, n);
                    break;
            }
        }
        mixed.push_back(m);
        alone[i].push_back(m);
    }

    AllStocksFilter all;
    run(all, mixed);
    for (std::size_t i = 0; i < stocks.size(); ++i) {
        SingleStockFilter from_mixed(stocks[i].symbol);
        const ReplayReport rep = run(from_mixed, mixed);
        SingleStockFilter from_alone(stocks[i].symbol);
        run(from_alone, alone[i]);

        EXPECT_EQ(rep.invariant_failures, 0u);
        EXPECT_EQ(from_mixed.stats().problems(), 0u) << stocks[i].symbol;
        EXPECT_EQ(from_mixed.book().order_count(), stocks[i].live.size()) << stocks[i].symbol;
        EXPECT_TRUE(state_of(from_mixed.book()) == state_of(from_alone.book())) << stocks[i].symbol;
        EXPECT_TRUE(state_of(from_mixed.book()) == state_of(all.find(stocks[i].symbol)->book()))
            << stocks[i].symbol;
        for (std::uint64_t ref : stocks[i].live) EXPECT_TRUE(from_mixed.book().contains(ref));
    }
}

// ---------------------------------------------------------------------------------------------
// Global system messages
// ---------------------------------------------------------------------------------------------

TEST(StockFilter, SystemMessagesTakeTheMarketWidePath) {
    std::vector<Msg> msgs = {system_event('O', 1), system_event('S', 2)};
    for (const Msg& m : scenario()) msgs.push_back(m);
    msgs.push_back(system_event('Q', 10));
    msgs.push_back(add_order(kAapl, 1004, 'S', 10, "AAPL", 2'916'000, 11));
    msgs.push_back(system_event('M', 12));
    msgs.push_back(system_event('C', 13));

    SingleStockFilter aapl("AAPL");
    const ReplayReport rep = run(aapl, msgs);
    const auto& events = aapl.feed().system_events();
    ASSERT_EQ(events.size(), 5u);  // every S message, though its locate (0) is not AAPL's
    EXPECT_EQ(events[0].code, 'O');
    EXPECT_EQ(events[2].code, 'Q');
    EXPECT_EQ(events[4].code, 'C');
    EXPECT_EQ(aapl.phase(), MarketPhase::PostMarket);  // Q then M moved the phase
    // Not counted as another stock, not held, not applied to the book.
    EXPECT_EQ(aapl.other_stock_messages(), 2u);  // only NVDA's A and X
    EXPECT_EQ(aapl.pending().held(), 0u);
    EXPECT_EQ(rep.applied_messages, 3u);  // AAPL's A, E and the second A
    EXPECT_EQ(aapl.book().order_count(), 2u);

    // The phase each AAPL event saw is the one in force when it arrived: the book is never
    // locked or crossed here, so check the label through a crossing add after the open.
    SingleStockFilter crossed("AAPL");
    run(crossed, {stock_directory(kAapl, "AAPL", 1), system_event('Q', 2),
                  add_order(kAapl, 1, 'S', 10, "AAPL", 100, 3),
                  add_order(kAapl, 2, 'B', 10, "AAPL", 200, 4)});
    EXPECT_EQ(crossed.stats().crossed[static_cast<int>(MarketPhase::RegularHours)], 1u);
    EXPECT_EQ(crossed.stats().crossed[static_cast<int>(MarketPhase::PreMarket)], 0u);
}

TEST(StockFilter, AllStocksFilterAlsoSeesSystemMessagesOnce) {
    AllStocksFilter all;
    std::vector<Msg> msgs = {system_event('O', 1)};
    for (const Msg& m : scenario()) msgs.push_back(m);
    msgs.push_back(system_event('C', 9));
    run(all, msgs);
    EXPECT_EQ(all.feed().system_events().size(), 2u);
    EXPECT_EQ(all.unregistered_locate_messages(), 0u);  // locate 0 is never "unregistered"
}

// ---------------------------------------------------------------------------------------------
// Header-first filtering (Stage 3): skipping other stocks' field decode changes no result.
// ---------------------------------------------------------------------------------------------
namespace {
std::vector<std::uint8_t> two_stock_day(bool bad_other_side) {
    std::vector<Msg> m;
    m.push_back(system_event('O', 1));
    m.push_back(stock_directory(14, "NVDA", 2));
    m.push_back(add_order(14, 1, 'B', 100, "NVDA", 1'000'000, 3));  // before AAPL resolves: held
    m.push_back(stock_directory(13, "AAPL", 4));
    m.push_back(system_event('Q', 5));
    for (std::uint64_t i = 0; i < 200; ++i) {
        m.push_back(add_order(13, 1000 + i, i % 2 ? 'S' : 'B', 100, "AAPL",
                              i % 2 ? 1'500'100u : 1'500'000u, 10 + i));
        Msg other = add_order(14, 5000 + i, 'S', 100, "NVDA", 1'000'100, 10 + i);
        if (bad_other_side && i == 50) other.bytes[19] = 'X';  // invalid Buy/Sell indicator
        m.push_back(other);
        if (i % 3 == 0) m.push_back(executed(13, 1000 + i, 10, 11 + i));
        if (i % 4 == 0) m.push_back(del(14, 5000 + i, 11 + i));
    }
    m.push_back(system_event('M', 900));
    m.push_back(add_order(14, 9999, 'B', 1, "NVDA", 1, 950));  // the last message: another stock
    return frames(m);
}

ReplayReport run(const std::vector<std::uint8_t>& data, bool validate_all, SingleStockFilter& f) {
    MemorySource src(Bytes(data.data(), data.size()), 7);
    ReplayOptions opt;
    opt.validate_all = validate_all;
    return replay(src, f, opt);
}
}  // namespace

TEST(HeaderFirst, SkippingOtherStocksChangesNoCountOrBook) {
    const auto data = two_stock_day(false);
    SingleStockFilter fast("AAPL"), full("AAPL");
    const ReplayReport a = run(data, false, fast);
    const ReplayReport b = run(data, true, full);
    EXPECT_GT(a.header_only, 200u);  // NVDA's adds and deletes after AAPL resolved
    EXPECT_EQ(b.header_only, 0u);
    EXPECT_EQ(a.frames, b.frames);
    EXPECT_EQ(a.decode_errors, 0u);
    EXPECT_EQ(a.applied_messages, b.applied_messages);
    EXPECT_EQ(fast.other_stock_messages(), full.other_stock_messages());
    EXPECT_EQ(fast.market_wide_messages(), full.market_wide_messages());
    EXPECT_EQ(fast.pending_discarded(), full.pending_discarded());
    EXPECT_EQ(fast.last_timestamp_ns(), full.last_timestamp_ns());  // 950: a skipped message
    EXPECT_EQ(fast.last_timestamp_ns(), 950u);
    EXPECT_EQ(fast.book().order_count(), full.book().order_count());
    EXPECT_EQ(fast.stats().book_modifications, full.stats().book_modifications);
    EXPECT_EQ(fast.book().depth(ob::Side::Buy, 5).size(), full.book().depth(ob::Side::Buy, 5).size());
}

TEST(HeaderFirst, ABadFieldInAnotherStocksMessageIsOnlyCaughtWithValidateAll) {
    const auto data = two_stock_day(true);
    SingleStockFilter fast("AAPL"), full("AAPL");
    const ReplayReport a = run(data, false, fast);
    const ReplayReport b = run(data, true, full);
    EXPECT_EQ(a.decode_errors, 0u);  // not decoded, so not checked (the documented trade-off)
    EXPECT_EQ(b.decode_errors, 1u);  // Stage 2 behaviour
    // Either way, AAPL's book is the same.
    EXPECT_EQ(fast.book().order_count(), full.book().order_count());
    EXPECT_EQ(fast.stats().book_modifications, full.stats().book_modifications);
}

TEST(HeaderFirst, AWrongLengthIsStillAnErrorWithoutValidateAll) {
    auto m = std::vector<Msg>{system_event('O', 1), stock_directory(13, "AAPL", 2),
                              add_order(14, 1, 'B', 1, "NVDA", 1, 3)};
    m.back().bytes.push_back(0);  // one byte longer than the spec
    const auto data = frames(m);
    SingleStockFilter f("AAPL");
    const ReplayReport r = run(data, false, f);
    EXPECT_EQ(r.decode_errors, 1u);
    EXPECT_EQ(r.header_only, 0u);
}
