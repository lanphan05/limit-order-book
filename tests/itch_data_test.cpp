// Real market-data integration test (step 9): replays a complete AAPL trading day from a Nasdaq
// TotalView-ITCH 5.0 file and checks symbol resolution, decoding, structural consistency,
// snapshot sanity, reproducibility and the absence of order-reference errors.
//
// The data file is NOT in the repository (3.3 GiB; see README, "Download and verify"). The file
// is taken from $ITCH_DATA_FILE, else data/12302019.NASDAQ_ITCH50.gz in the source tree. If it
// is missing, every test is SKIPPED, not failed, so CI and fresh clones stay green.
//
//   ITCH_DATA_FILE=data/12302019.NASDAQ_ITCH50.gz ./build/itch_data_tests
//   cmake -S . -B build -DOB_DATA_TESTS=ON && ctest --test-dir build -L data   (about 1-2 min)
//
// What passing means: the feed is internally consistent with our model of the book (every
// reference resolves, nothing is over-executed, the book never breaks its invariants, prices
// look like AAPL's). It does NOT prove the rebuilt book matches the historical Nasdaq book:
// there is no independent reference here (no vendor depth snapshots to compare against). A
// systematic error that is self-consistent, such as a wrong but uniform price scale, would
// pass the structural checks; the price-range and recorded-value checks narrow that down, but
// only an external reference could rule it out.

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "orderbook/book_snapshot.hpp"
#include "orderbook/itch_replay.hpp"

using namespace ob::itch;
using ob::Side;

namespace {

std::string data_path() {
    if (const char* env = std::getenv("ITCH_DATA_FILE"); env != nullptr && *env != '\0') {
        return env;
    }
    return OB_DEFAULT_ITCH_DATA;
}

bool readable(const std::string& path) {
    return std::ifstream(path, std::ios::binary).good();
}

constexpr std::uint64_t kSec = 1'000'000'000;

// The result of the one full-day replay shared by the tests below.
struct DayRun {
    std::string path;
    std::string trading_date;
    ReplayReport report;
    std::unique_ptr<SingleStockFilter> sink;
    std::vector<BookSnapshot> snapshots;
};

}  // namespace

class AaplTradingDay : public ::testing::Test {
  protected:
    static void SetUpTestSuite() {
        run_ = new DayRun;
        run_->path = data_path();
        if (!readable(run_->path)) return;
        run_->trading_date = trading_date_from_path(run_->path).value_or("");
        GzipFileSource source(run_->path);
        if (!source.is_open()) return;
        run_->sink = std::make_unique<SingleStockFilter>("AAPL");
        SingleStockFilter& sink = *run_->sink;
        ReplayOptions opt;
        opt.check_every = 100'000;  // full O(n) audit of the book every 100k AAPL messages
        opt.snapshot_times_ns = {(9 * 3600 + 30 * 60) * kSec, 12 * 3600 * kSec, 16 * 3600 * kSec};
        opt.on_snapshot_time = [&](std::uint64_t t) {
            BookSnapshot s = capture_snapshot(sink.book(), 10);
            s.time_ns = t;
            s.last_update_ns = sink.engine().last_update_ns();
            run_->snapshots.push_back(std::move(s));
        };
        run_->report = replay(source, sink, opt);
    }
    static void TearDownTestSuite() {
        delete run_;
        run_ = nullptr;
    }
    void SetUp() override {
        if (!run_->sink) {
            GTEST_SKIP() << "no ITCH data file at " << run_->path
                         << " (set ITCH_DATA_FILE; see README, Download and verify)";
        }
    }
    static bool is_sample_day() { return run_->trading_date == "2019-12-30"; }

    static DayRun* run_;
};

DayRun* AaplTradingDay::run_ = nullptr;

TEST_F(AaplTradingDay, ResolvesTheSymbolFromTheFeedsOwnDirectory) {
    const SingleStockFilter& sink = *run_->sink;
    ASSERT_TRUE(sink.locate().has_value());
    EXPECT_EQ(sink.directory().symbol(*sink.locate()), "AAPL");
    EXPECT_EQ(sink.directory().locate("AAPL"), sink.locate());
    EXPECT_EQ(sink.invalid_directory_symbols(), 0u);
    if (is_sample_day()) {
        EXPECT_EQ(*sink.locate(), 13u);  // what this day's directory says; not hard-coded above
        EXPECT_EQ(sink.directory().size(), 8906u);
    }
}

TEST_F(AaplTradingDay, DecodesAndReplaysTheWholeFile) {
    const ReplayReport& rep = run_->report;
    const SingleStockFilter& sink = *run_->sink;
    EXPECT_TRUE(rep.complete()) << "the feed did not end cleanly";
    EXPECT_EQ(rep.decode_errors, 0u);
    EXPECT_TRUE(rep.source_error.empty()) << rep.source_error;
    std::uint64_t aapl = 0;
    for (const auto c : sink.stats().messages) aapl += c;
    EXPECT_GT(aapl, 0u);
    // Every decoded message is accounted for exactly once.
    EXPECT_EQ(sink.market_wide_messages() + sink.other_stock_messages() + sink.pending_discarded() +
                  sink.pending().held() + aapl,
              rep.frames - rep.decode_errors);
    // System events arrived in the order of a normal day: O S Q M E C.
    std::string codes;
    for (const auto& e : sink.feed().system_events()) codes += e.code;
    EXPECT_EQ(codes, "OSQMEC");
}

TEST_F(AaplTradingDay, BookStaysStructurallyConsistent) {
    const ReplayReport& rep = run_->report;
    EXPECT_GT(rep.invariant_checks, 10u);
    EXPECT_EQ(rep.invariant_failures, 0u) << rep.first_invariant_error;
    std::string error;
    EXPECT_TRUE(run_->sink->book().check_invariants(&error)) << error;
    const ReplayStats& s = run_->sink->stats();
    const auto regular = static_cast<std::size_t>(MarketPhase::RegularHours);
    EXPECT_EQ(s.crossed[regular], 0u) << "AAPL's book crossed during regular hours";
}

TEST_F(AaplTradingDay, NoOrderReferenceErrorsOnACompleteFeed) {
    const ReplayStats& s = run_->sink->stats();
    EXPECT_EQ(s.unknown_ref, 0u);
    EXPECT_EQ(s.over_reduction, 0u);
    EXPECT_EQ(s.zero_share_reduction, 0u);
    EXPECT_EQ(s.duplicate_add_ref, 0u);
    EXPECT_EQ(s.invalid_add, 0u);
    EXPECT_EQ(s.replace_ref_reused, 0u);
    EXPECT_EQ(s.symbol_mismatch, 0u);
    EXPECT_EQ(run_->sink->pending().overflow(), 0u);
    // Every order message that arrived was applied.
    auto n = [&](char c) { return s.messages[static_cast<unsigned char>(c)]; };
    EXPECT_EQ(s.added_orders, n('A') + n('F'));
    EXPECT_EQ(s.executions, n('E') + n('C'));
    EXPECT_EQ(s.partial_cancels, n('X'));
    EXPECT_EQ(s.deleted_orders, n('D'));
    EXPECT_EQ(s.replaced_orders, n('U'));
}

TEST_F(AaplTradingDay, SnapshotsAreSensible) {
    ASSERT_EQ(run_->snapshots.size(), 3u);
    for (const BookSnapshot& s : run_->snapshots) {
        SCOPED_TRACE(format_time_of_day(s.time_ns));
        ASSERT_TRUE(s.best_bid && s.best_ask) << "a side is empty";
        EXPECT_LT(*s.best_bid, *s.best_ask) << "locked or crossed";
        EXPECT_GT(*s.spread(), 0);
        EXPECT_LE(*s.spread(), 10'000) << "spread over $1.00";
        // AAPL traded between about $50 and $500 in every year this format has existed (split
        // adjusted or not); a wrong price scale would fall far outside.
        for (const auto p : {*s.best_bid, *s.best_ask}) {
            EXPECT_GE(p, 50 * 10'000);
            EXPECT_LE(p, 500 * 10'000);
        }
        EXPECT_EQ(s.orders, s.bid_total.orders + s.ask_total.orders);
        EXPECT_LE(s.last_update_ns, s.time_ns);
        std::uint64_t top_bid = 0;
        for (std::size_t i = 0; i < s.bids.size(); ++i) {
            top_bid += s.bids[i].quantity;
            if (i > 0) {
                EXPECT_LT(s.bids[i].price, s.bids[i - 1].price);
            }
        }
        EXPECT_LE(top_bid, s.bid_total.quantity);
        for (std::size_t i = 1; i < s.asks.size(); ++i) {
            EXPECT_GT(s.asks[i].price, s.asks[i - 1].price);
        }
    }
    // The book is busier during the day than at the open.
    EXPECT_GT(run_->snapshots[1].orders, run_->snapshots[0].orders);
}

// Exact values recorded from the 2019-12-30 sample file. Any change to decoding, routing or the
// book that alters them fails here. Skipped for other trading days.
TEST_F(AaplTradingDay, StatisticsMatchTheRecordedRun) {
    if (!is_sample_day()) GTEST_SKIP() << "recorded values exist only for 2019-12-30";
    const ReplayReport& rep = run_->report;
    const SingleStockFilter& sink = *run_->sink;
    const ReplayStats& s = sink.stats();
    auto n = [&](char c) { return s.messages[static_cast<unsigned char>(c)]; };
    EXPECT_EQ(rep.frames, 268'744'780u);
    EXPECT_EQ(sink.market_wide_messages(), 8'916u);
    EXPECT_EQ(sink.other_stock_messages(), 267'216'000u);
    EXPECT_EQ(n('A'), 695'972u);
    EXPECT_EQ(n('F'), 2'772u);
    EXPECT_EQ(n('E'), 60'203u);
    EXPECT_EQ(n('C'), 340u);
    EXPECT_EQ(n('X'), 1'467u);
    EXPECT_EQ(n('D'), 654'457u);
    EXPECT_EQ(n('U'), 96'968u);
    EXPECT_EQ(s.book_modifications, 1'512'179u);
    EXPECT_EQ(s.added_shares, 69'498'920u);
    EXPECT_EQ(s.executed_shares_e, 5'038'952u);
    EXPECT_EQ(s.executed_shares_c_printable, 21'333u);
    EXPECT_EQ(s.executed_shares_c_non_printable, 24'748u);
    EXPECT_EQ(s.cancelled_shares, 176'184u);
    EXPECT_EQ(s.peak_orders, 27'110u);
    EXPECT_EQ(s.peak_orders_ns, 57'598'236'007'857u);  // 15:59:58.236007857
    EXPECT_EQ(sink.book().order_count(), 0u);          // every order is gone after the close

    const auto& snap = run_->snapshots;
    ASSERT_EQ(snap.size(), 3u);
    EXPECT_EQ(snap[0].orders, 835u);
    EXPECT_EQ(snap[0].best_bid, 2'895'300);
    EXPECT_EQ(snap[0].best_ask, 2'897'400);
    EXPECT_EQ(snap[0].bid_total.quantity, 20'266u);
    EXPECT_EQ(snap[0].ask_total.quantity, 63'201u);
    EXPECT_EQ(snap[1].orders, 21'657u);
    EXPECT_EQ(snap[1].best_bid, 2'904'500);
    EXPECT_EQ(snap[1].best_ask, 2'904'900);
    EXPECT_EQ(snap[2].orders, 27'106u);
    EXPECT_EQ(snap[2].best_bid, 2'916'300);
    EXPECT_EQ(snap[2].best_ask, 2'917'300);
    EXPECT_EQ(snap[2].bid_total.quantity, 2'177'901u);
    EXPECT_EQ(snap[2].ask_total.quantity, 1'126'043u);
}

// Two independent replays of the same bytes give identical results (no dependence on hash
// iteration order, timing or leftover state). Uses the first 5M frames to keep it quick.
TEST_F(AaplTradingDay, StatisticsAreReproducible) {
    struct Result {
        ReplayReport rep;
        ReplayStats stats;
        std::vector<ob::OrderBook::LevelSummary> bids, asks;
        std::size_t orders = 0;
    };
    auto once = [&] {
        GzipFileSource source(run_->path);
        SingleStockFilter sink("AAPL");
        ReplayOptions opt;
        opt.max_frames = 5'000'000;
        Result r;
        r.rep = replay(source, sink, opt);
        r.stats = sink.stats();
        r.bids = sink.book().depth(Side::Buy, 1000);
        r.asks = sink.book().depth(Side::Sell, 1000);
        r.orders = sink.book().order_count();
        return r;
    };
    const Result a = once();
    const Result b = once();
    EXPECT_EQ(a.rep.frames, b.rep.frames);
    EXPECT_EQ(a.rep.applied_messages, b.rep.applied_messages);
    EXPECT_EQ(a.stats.messages, b.stats.messages);
    EXPECT_EQ(a.stats.book_modifications, b.stats.book_modifications);
    EXPECT_EQ(a.stats.added_shares, b.stats.added_shares);
    EXPECT_EQ(a.stats.peak_orders, b.stats.peak_orders);
    EXPECT_EQ(a.orders, b.orders);
    ASSERT_EQ(a.bids.size(), b.bids.size());
    ASSERT_EQ(a.asks.size(), b.asks.size());
    for (std::size_t i = 0; i < a.bids.size(); ++i) {
        EXPECT_EQ(a.bids[i].price, b.bids[i].price);
        EXPECT_EQ(a.bids[i].quantity, b.bids[i].quantity);
        EXPECT_EQ(a.bids[i].orders, b.bids[i].orders);
    }
    for (std::size_t i = 0; i < a.asks.size(); ++i) {
        EXPECT_EQ(a.asks[i].price, b.asks[i].price);
        EXPECT_EQ(a.asks[i].quantity, b.asks[i].quantity);
    }
    EXPECT_GT(a.orders, 0u);  // 5M frames reaches pre-market, so the book is not empty
}
