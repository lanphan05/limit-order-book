// Tests for the Stage 3 measurement tools: TimedSource, LatencyHistogram and the timing hooks
// in replay(). The key property: turning timing on never changes what a replay computes.

#include "orderbook/replay_timing.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

#include "itch_fixtures.hpp"
#include "orderbook/itch_replay.hpp"
#include "orderbook/stock_filter.hpp"

using namespace ob::itch;
using namespace itch_fixtures;

namespace {

// A small two-stock day: directory, market open, adds, executions, cancels, a replace, a delete
// and messages for another stock.
std::vector<std::uint8_t> sample_day() {
    std::vector<Msg> m;
    m.push_back(system_event('O', 1));
    m.push_back(stock_directory(13, "AAPL", 2));
    m.push_back(stock_directory(14, "NVDA", 2));
    m.push_back(system_event('Q', 10));
    for (std::uint64_t i = 0; i < 40; ++i) {
        const std::uint16_t loc = i % 3 == 0 ? 14 : 13;
        const char side = i % 2 == 0 ? 'B' : 'S';
        const auto step = static_cast<std::uint32_t>(100 * (i % 5));
        const std::uint32_t price = side == 'B' ? 1'500'000 - step : 1'501'000 + step;
        m.push_back(add_order(loc, 100 + i, side, 100, loc == 13 ? "AAPL" : "NVDA", price, 20 + i));
    }
    m.push_back(executed(13, 101, 30, 100));
    m.push_back(cancel(13, 102, 10, 101));
    m.push_back(replace(13, 104, 500, 50, 1'500'500, 102));
    m.push_back(del(14, 100, 103));
    m.push_back(executed_with_price(13, 105, 100, 'Y', 1'501'050, 104));
    m.push_back(system_event('M', 200));
    return frames(m);
}

}  // namespace

TEST(LatencyHistogram, SmallValuesAreExact) {
    LatencyHistogram h;
    for (std::uint64_t v = 1; v <= 50; ++v) h.add(v);
    EXPECT_EQ(h.count(), 50u);
    EXPECT_EQ(h.percentile(50), 25u);
    EXPECT_EQ(h.percentile(100), 50u);
    EXPECT_EQ(h.max(), 50u);
    EXPECT_DOUBLE_EQ(h.mean(), 25.5);
}

TEST(LatencyHistogram, EmptyHistogramReportsZero) {
    const LatencyHistogram h;
    EXPECT_EQ(h.count(), 0u);
    EXPECT_EQ(h.percentile(99), 0u);
    EXPECT_EQ(h.mean(), 0.0);
}

TEST(LatencyHistogram, PercentilesAreWithinOneBucketAndNeverUnderReport) {
    LatencyHistogram h;
    for (std::uint64_t v = 1; v <= 100'000; ++v) h.add(v);
    for (const double p : {50.0, 90.0, 99.0, 99.9}) {
        const auto exact = static_cast<std::uint64_t>(p / 100.0 * 100'000);
        const std::uint64_t got = h.percentile(p);
        EXPECT_GE(got, exact) << p;
        EXPECT_LE(static_cast<double>(got), static_cast<double>(exact) * (1.0 + 1.0 / 32)) << p;
    }
    EXPECT_EQ(h.percentile(100), 100'000u);
}

TEST(LatencyHistogram, BucketsAreContiguousAndCoverTheRange) {
    // Every value maps to a bucket whose upper bound is >= the value, and the next bucket starts
    // right after the previous one ends.
    for (std::size_t i = 0; i + 1 < LatencyHistogram::kBuckets; ++i) {
        const std::uint64_t upper = LatencyHistogram::bucket_upper(i);
        EXPECT_EQ(LatencyHistogram::bucket(upper), i);
        EXPECT_EQ(LatencyHistogram::bucket(upper + 1), i + 1);
    }
    EXPECT_EQ(LatencyHistogram::bucket(UINT64_MAX), LatencyHistogram::kBuckets - 1);
}

TEST(LatencyHistogram, HugeValuesAreClampedAndMergeAddsUp) {
    LatencyHistogram a, b;
    a.add(UINT64_MAX);
    b.add(10);
    b.add(20);
    a.merge(b);
    EXPECT_EQ(a.count(), 3u);
    EXPECT_EQ(a.max(), std::uint64_t{UINT32_MAX});
    EXPECT_EQ(a.percentile(100), std::uint64_t{UINT32_MAX});
    EXPECT_EQ(a.percentile(1), 10u);
}

TEST(TimedSource, PassesBytesThroughUnchangedAndCountsThem) {
    const std::vector<std::uint8_t> data = sample_day();
    MemorySource inner(Bytes(data.data(), data.size()), 7);
    TimedSource timed(inner);
    std::vector<std::uint8_t> out;
    std::uint8_t buf[64];
    for (std::ptrdiff_t n; (n = timed.read(buf, sizeof buf)) > 0;) {
        out.insert(out.end(), buf, buf + n);
    }
    EXPECT_EQ(out, data);
    EXPECT_EQ(timed.bytes(), data.size());
    EXPECT_EQ(timed.reads(), (data.size() + 6) / 7 + 1);  // the last read returns 0
}

TEST(ReplayTimingHooks, TimingDoesNotChangeTheReplay) {
    const std::vector<std::uint8_t> data = sample_day();

    MemorySource plain_src(Bytes(data.data(), data.size()), 5);
    SingleStockFilter plain("AAPL");
    const ReplayReport a = replay(plain_src, plain, ReplayOptions{});

    MemorySource timed_src(Bytes(data.data(), data.size()), 5);
    SingleStockFilter timed("AAPL");
    ReplayTiming t;
    t.sample_every = 1;  // every frame
    ReplayOptions opt;
    opt.timing = &t;
    const ReplayReport b = replay(timed_src, timed, opt);

    EXPECT_EQ(a.frames, b.frames);
    EXPECT_EQ(a.decode_errors, b.decode_errors);
    EXPECT_EQ(a.applied_messages, b.applied_messages);
    EXPECT_EQ(a.replay_problems, b.replay_problems);
    EXPECT_TRUE(b.complete());
    EXPECT_EQ(plain.book().order_count(), timed.book().order_count());
    EXPECT_EQ(plain.book().best_bid(), timed.book().best_bid());
    EXPECT_EQ(plain.book().best_ask(), timed.book().best_ask());
    EXPECT_EQ(plain.book().depth(ob::Side::Buy, 10).size(),
              timed.book().depth(ob::Side::Buy, 10).size());
    EXPECT_EQ(plain.stats().book_modifications, timed.stats().book_modifications);
}

TEST(ReplayTimingHooks, CountsAddUpWhenEveryFrameIsSampled) {
    const std::vector<std::uint8_t> data = sample_day();
    MemorySource src(Bytes(data.data(), data.size()));
    AllStocksFilter all;
    ReplayTiming t;
    t.sample_every = 1;
    ReplayOptions opt;
    opt.timing = &t;
    const ReplayReport r = replay(src, all, opt);

    EXPECT_EQ(t.frames, r.frames);
    EXPECT_EQ(t.decoded, r.frames);
    EXPECT_EQ(t.routed, r.applied_messages);
    EXPECT_EQ(t.decode.count(), r.frames);
    EXPECT_EQ(t.apply_routed.count(), r.applied_messages);
    EXPECT_EQ(t.apply_routed.count() + t.apply_other.count(), r.frames);
    std::uint64_t by_type = 0;
    for (const auto& h : t.apply_by_type) by_type += h.count();
    EXPECT_EQ(by_type, r.applied_messages);
    EXPECT_GT(t.apply_by_type[static_cast<unsigned char>('A')].count(), 0u);
    EXPECT_EQ(t.source_bytes, data.size());
    EXPECT_GE(t.total_ns, t.source_ns);
}

TEST(ReplayTimingHooks, SamplesEveryNthFrame) {
    const std::vector<std::uint8_t> data = sample_day();
    MemorySource src(Bytes(data.data(), data.size()));
    SingleStockFilter f("AAPL");
    ReplayTiming t;
    t.sample_every = 4;
    ReplayOptions opt;
    opt.timing = &t;
    const ReplayReport r = replay(src, f, opt);
    // A sampled frame is either decoded (and then applied or filtered) or skipped after its
    // header (another stock's message once AAPL is resolved).
    EXPECT_GT(r.header_only, 0u);
    EXPECT_EQ(t.header_only, r.header_only);
    EXPECT_EQ(t.decode.count() + t.skip.count(), r.frames / 4);
    EXPECT_EQ(t.apply_routed.count() + t.apply_other.count() + t.skip.count(), r.frames / 4);
}

TEST(ReplayTimingHooks, ValidateAllDecodesEveryFrame) {
    const std::vector<std::uint8_t> data = sample_day();
    MemorySource src(Bytes(data.data(), data.size()));
    SingleStockFilter f("AAPL");
    ReplayTiming t;
    t.sample_every = 1;
    ReplayOptions opt;
    opt.timing = &t;
    opt.validate_all = true;
    const ReplayReport r = replay(src, f, opt);
    EXPECT_EQ(r.header_only, 0u);
    EXPECT_EQ(t.skip.count(), 0u);
    EXPECT_EQ(t.decode.count(), r.frames);
}

TEST(ReplayTimingHooks, ResultsAreClearedBetweenRuns) {
    const std::vector<std::uint8_t> data = sample_day();
    ReplayTiming t;
    t.sample_every = 1;
    ReplayOptions opt;
    opt.timing = &t;
    for (int run = 0; run < 2; ++run) {
        MemorySource src(Bytes(data.data(), data.size()));
        SingleStockFilter f("AAPL");
        const ReplayReport r = replay(src, f, opt);
        EXPECT_EQ(t.decode.count() + t.skip.count(), r.frames) << run;
        EXPECT_EQ(t.source_bytes, data.size()) << run;
    }
}
