// Tests for order book snapshots (step 7): fields, CSV export, trading date, snapshot timing.

#include "orderbook/book_snapshot.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "itch_fixtures.hpp"
#include "orderbook/itch_replay.hpp"

using namespace ob::itch;
using namespace itch_fixtures;
using ob::OrderBook;
using ob::Side;

namespace {

constexpr std::uint64_t kSec = 1'000'000'000;
constexpr std::uint64_t kHour = 3600 * kSec;

std::size_t count_fields(const std::string& line) {
    return static_cast<std::size_t>(std::count(line.begin(), line.end(), ',')) + 1;
}

std::vector<std::string> split(std::string line) {
    if (!line.empty() && line.back() == '\n') line.pop_back();
    std::vector<std::string> out;
    std::size_t pos = 0;
    while (true) {
        const std::size_t comma = line.find(',', pos);
        out.push_back(line.substr(pos, comma == std::string::npos ? comma : comma - pos));
        if (comma == std::string::npos) return out;
        pos = comma + 1;
    }
}

// Bids 100 @ 10.00 (2 orders: 60 + 40) and 50 @ 9.99; asks 70 @ 10.02.
OrderBook sample_book() {
    OrderBook b;
    EXPECT_EQ(b.add_resting(1, Side::Buy, 100'000, 60), OrderBook::ReplayResult::Ok);
    EXPECT_EQ(b.add_resting(2, Side::Buy, 100'000, 40), OrderBook::ReplayResult::Ok);
    EXPECT_EQ(b.add_resting(3, Side::Buy, 99'900, 50), OrderBook::ReplayResult::Ok);
    EXPECT_EQ(b.add_resting(4, Side::Sell, 100'200, 70), OrderBook::ReplayResult::Ok);
    return b;
}

}  // namespace

TEST(BookSnapshot, SideSummaryTotalsTheWholeSide) {
    const OrderBook b = sample_book();
    const auto bids = b.side_summary(Side::Buy);
    EXPECT_EQ(bids.levels, 2u);
    EXPECT_EQ(bids.orders, 3u);
    EXPECT_EQ(bids.quantity, 150u);
    const auto asks = b.side_summary(Side::Sell);
    EXPECT_EQ(asks.levels, 1u);
    EXPECT_EQ(asks.orders, 1u);
    EXPECT_EQ(asks.quantity, 70u);
    EXPECT_EQ(OrderBook().side_summary(Side::Buy).quantity, 0u);
}

TEST(BookSnapshot, CaptureFillsEveryBookField) {
    const BookSnapshot s = capture_snapshot(sample_book(), 1);
    EXPECT_EQ(s.best_bid, 100'000);
    EXPECT_EQ(s.best_ask, 100'200);
    EXPECT_EQ(s.spread(), 200);
    EXPECT_EQ(s.orders, 4u);
    EXPECT_EQ(s.bid_total.quantity, 150u);  // the whole side, not just the top level
    EXPECT_EQ(s.ask_total.quantity, 70u);
    ASSERT_EQ(s.bids.size(), 1u);  // top N = 1
    EXPECT_EQ(s.bids[0].quantity, 100u);
    EXPECT_EQ(s.bids[0].orders, 2u);
    EXPECT_FALSE(capture_snapshot(OrderBook(), 5).spread().has_value());
}

TEST(BookSnapshot, PricesAreFormattedExactly) {
    EXPECT_EQ(format_price(2'895'300), "289.5300");
    EXPECT_EQ(format_price(1), "0.0001");
    EXPECT_EQ(format_price(0), "0.0000");
    EXPECT_EQ(format_price(-100), "-0.0100");  // a crossed book's spread
    EXPECT_EQ(format_price(-2'895'300), "-289.5300");
}

TEST(BookSnapshot, CsvHasOneRowPerSnapshotWithEmptyMissingLevels) {
    BookSnapshot s = capture_snapshot(sample_book(), 3);
    s.trading_date = "2019-12-30";
    s.symbol = "AAPL";
    s.stock_locate = 13;
    s.timed = true;
    s.time_ns = 9 * kHour + 30 * 60 * kSec;
    s.last_update_ns = s.time_ns - 5;
    const std::string header = snapshot_csv_header(3);
    const std::string row = snapshot_csv_row(s, 3);
    EXPECT_EQ(count_fields(header), 18u + 2 * 3 * 3);
    EXPECT_EQ(count_fields(row), count_fields(header));
    const auto h = split(header);
    const auto r = split(row);
    auto field = [&](const std::string& name) {
        const auto it = std::find(h.begin(), h.end(), name);
        EXPECT_NE(it, h.end()) << name;
        return r[static_cast<std::size_t>(it - h.begin())];
    };
    EXPECT_EQ(field("trading_date"), "2019-12-30");
    EXPECT_EQ(field("snapshot_time"), "09:30:00.000000000");
    EXPECT_EQ(field("snapshot_time_ns"), "34200000000000");
    EXPECT_EQ(field("kind"), "time");
    EXPECT_EQ(field("symbol"), "AAPL");
    EXPECT_EQ(field("stock_locate"), "13");
    EXPECT_EQ(field("last_update_time"), "09:29:59.999999995");
    EXPECT_EQ(field("best_bid"), "10.0000");
    EXPECT_EQ(field("best_ask"), "10.0200");
    EXPECT_EQ(field("spread"), "0.0200");
    EXPECT_EQ(field("orders"), "4");
    EXPECT_EQ(field("total_bid_shares"), "150");
    EXPECT_EQ(field("total_ask_shares"), "70");
    EXPECT_EQ(field("bid_levels"), "2");
    EXPECT_EQ(field("bid_price_2"), "9.9900");
    EXPECT_EQ(field("bid_shares_1"), "100");
    EXPECT_EQ(field("bid_orders_1"), "2");
    EXPECT_EQ(field("bid_price_3"), "");  // the book has only 2 bid levels
    EXPECT_EQ(field("ask_price_1"), "10.0200");
    EXPECT_EQ(field("ask_shares_2"), "");
}

TEST(BookSnapshot, EmptyBookRowHasEmptyPrices) {
    BookSnapshot s = capture_snapshot(OrderBook(), 2);
    s.symbol = "ZZZZ";
    const auto r = split(snapshot_csv_row(s, 2));
    const auto h = split(snapshot_csv_header(2));
    ASSERT_EQ(r.size(), h.size());
    for (const char* name : {"best_bid", "best_ask", "spread", "last_update_time"}) {
        const auto i = static_cast<std::size_t>(std::find(h.begin(), h.end(), name) - h.begin());
        EXPECT_EQ(r[i], "") << name;
    }
}

TEST(BookSnapshot, TradingDateComesFromTheNasdaqFileName) {
    EXPECT_EQ(trading_date_from_path("data/12302019.NASDAQ_ITCH50.gz"), "2019-12-30");
    EXPECT_EQ(trading_date_from_path("12302019.NASDAQ_ITCH50"), "2019-12-30");
    EXPECT_EQ(trading_date_from_path("/a/b/02292020.NASDAQ_ITCH50.gz"), "2020-02-29");  // leap
    EXPECT_FALSE(trading_date_from_path("02292019.NASDAQ_ITCH50.gz"));  // not a leap year
    EXPECT_FALSE(trading_date_from_path("13012019.NASDAQ_ITCH50.gz"));  // month 13
    EXPECT_FALSE(trading_date_from_path("sample.itch"));
    EXPECT_FALSE(trading_date_from_path("123020190.gz"));      // 9 digits: not MMDDYYYY
    EXPECT_FALSE(trading_date_from_path("12302019/data.gz"));  // date in a directory name only
    EXPECT_EQ(parse_trading_date("2019-12-30"), "2019-12-30");
    EXPECT_FALSE(parse_trading_date("2019-13-01"));
    EXPECT_FALSE(parse_trading_date("12/30/2019"));
    EXPECT_FALSE(parse_trading_date("2019-12-3"));
}

TEST(BookSnapshot, TimesAcceptAmPm) {
    EXPECT_EQ(parse_time_of_day("09:30 AM"), 9 * kHour + 30 * 60 * kSec);
    EXPECT_EQ(parse_time_of_day("12:00 PM"), 12 * kHour);
    EXPECT_EQ(parse_time_of_day("04:00 PM"), 16 * kHour);
    EXPECT_EQ(parse_time_of_day("4:00pm"), 16 * kHour);
    EXPECT_EQ(parse_time_of_day("12:30 AM"), 30 * 60 * kSec);
    EXPECT_EQ(parse_time_of_day("11:59:59.5 PM"),
              23 * kHour + 59 * 60 * kSec + 59 * kSec + kSec / 2);
    EXPECT_FALSE(parse_time_of_day("13:00 PM"));
    EXPECT_FALSE(parse_time_of_day("00:30 AM"));
    EXPECT_FALSE(parse_time_of_day("PM"));
    EXPECT_FALSE(parse_time_of_day(" PM"));
}

// End to end through the driver: the 09:30 snapshot includes a message stamped exactly 09:30
// and excludes one stamped a nanosecond later; times come from the feed, not the clock.
TEST(BookSnapshot, ReplaySnapshotIsTheBookAfterMessagesAtTheTargetTime) {
    const std::uint64_t open = 9 * kHour + 30 * 60 * kSec;
    const std::vector<Msg> msgs = {
        stock_directory(13, "AAPL", 3 * kHour),
        add_order(13, 1, 'B', 100, "AAPL", 2'895'300, open - kSec),
        add_order(13, 2, 'S', 200, "AAPL", 2'897'400, open - kSec),
        add_order(14, 9, 'B', 100, "MSFT", 1'500'000, open - 10),  // another stock, later
        add_order(13, 3, 'B', 50, "AAPL", 2'895'300, open),        // exactly 09:30: included
        add_order(13, 4, 'S', 10, "AAPL", 2'895'400, open + 1),    // after: excluded
    };
    const auto data = frames(msgs);
    MemorySource src(Bytes(data.data(), data.size()), 3);
    SingleStockFilter sink("AAPL");
    std::vector<BookSnapshot> snaps;
    ReplayOptions opt;
    opt.snapshot_times_ns = {open};
    opt.on_snapshot_time = [&](std::uint64_t t) {
        BookSnapshot s = capture_snapshot(sink.book(), 5);
        s.time_ns = t;
        s.last_update_ns = sink.engine().last_update_ns();
        snaps.push_back(s);
    };
    replay(src, sink, opt);
    ASSERT_EQ(snaps.size(), 1u);
    const BookSnapshot& s = snaps[0];
    EXPECT_EQ(s.time_ns, open);
    EXPECT_EQ(s.last_update_ns, open);  // AAPL's last message at or before 09:30
    EXPECT_EQ(s.orders, 3u);
    EXPECT_EQ(s.best_bid, 2'895'300);
    EXPECT_EQ(s.best_ask, 2'897'400);  // the 289.54 ask came 1 ns later
    EXPECT_EQ(s.spread(), 2'100);
    EXPECT_EQ(s.bid_total.quantity, 150u);
    EXPECT_EQ(s.ask_total.quantity, 200u);
    EXPECT_EQ(sink.book().order_count(), 4u);  // and the replay went on afterwards
}
