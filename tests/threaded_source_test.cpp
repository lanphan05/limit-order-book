// ThreadedSource: the bytes, end of data and errors must be exactly those of the inner source,
// whatever the chunk sizes, and a replay through it must equal a direct replay.

#include "orderbook/threaded_source.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "itch_fixtures.hpp"
#include "orderbook/itch_replay.hpp"
#include "orderbook/stock_filter.hpp"

using namespace ob::itch;
using namespace itch_fixtures;

namespace {

std::vector<std::uint8_t> pattern(std::size_t n) {
    std::vector<std::uint8_t> v(n);
    for (std::size_t i = 0; i < n; ++i) v[i] = static_cast<std::uint8_t>((i * 131 + 7) % 251);
    return v;
}

// Reads everything from `src` with reads of `request` bytes; returns the final status.
std::ptrdiff_t drain(ByteSource& src, std::size_t request, std::vector<std::uint8_t>& out) {
    std::vector<std::uint8_t> buf(request);
    while (true) {
        const std::ptrdiff_t n = src.read(buf.data(), buf.size());
        if (n <= 0) return n;
        out.insert(out.end(), buf.begin(), buf.begin() + n);
    }
}

// Delivers `data`, then fails with an error (like a corrupt .gz after some good bytes).
class FailingSource final : public ByteSource {
  public:
    explicit FailingSource(std::vector<std::uint8_t> data) : data_(std::move(data)) {}
    std::ptrdiff_t read(std::uint8_t* dst, std::size_t n) override {
        if (pos_ == data_.size()) return -1;
        const std::size_t count = std::min({n, std::size_t{5}, data_.size() - pos_});
        std::copy_n(data_.begin() + static_cast<std::ptrdiff_t>(pos_), count, dst);
        pos_ += count;
        return static_cast<std::ptrdiff_t>(count);
    }
    std::string error() const override { return "gzip read failed: test"; }

  private:
    std::vector<std::uint8_t> data_;
    std::size_t pos_ = 0;
};

}  // namespace

TEST(ThreadedSource, DeliversExactlyTheInnerBytesForAnyChunking) {
    const std::vector<std::uint8_t> data = pattern(100'003);
    for (const std::size_t inner_chunk : {std::size_t{1}, std::size_t{7}, std::size_t{4096}}) {
        for (const std::size_t chunk : {std::size_t{1}, std::size_t{3}, std::size_t{1000}, std::size_t{1} << 20}) {
            for (const std::size_t slots : {std::size_t{2}, std::size_t{8}}) {
                MemorySource inner(ob::itch::Bytes(data.data(), data.size()), inner_chunk);
                ThreadedSource src(inner, chunk, slots);
                std::vector<std::uint8_t> out;
                EXPECT_EQ(drain(src, 777, out), 0);
                EXPECT_EQ(out, data) << inner_chunk << " " << chunk << " " << slots;
                EXPECT_EQ(src.read(out.data(), 1), 0);  // end of data stays final
            }
        }
    }
}

TEST(ThreadedSource, EmptyInputEndsCleanly) {
    MemorySource inner(ob::itch::Bytes{});
    ThreadedSource src(inner);
    std::uint8_t b = 0;
    EXPECT_EQ(src.read(&b, 1), 0);
    EXPECT_EQ(src.error(), "");
}

TEST(ThreadedSource, BytesBeforeAnErrorArriveThenTheErrorWithItsMessage) {
    const std::vector<std::uint8_t> data = pattern(1234);
    FailingSource inner(data);
    ThreadedSource src(inner, 100, 3);
    std::vector<std::uint8_t> out;
    EXPECT_EQ(drain(src, 64, out), -1);
    EXPECT_EQ(out, data);
    EXPECT_EQ(src.error(), "gzip read failed: test");
    std::uint8_t b = 0;
    EXPECT_EQ(src.read(&b, 1), -1);  // the error stays final
}

TEST(ThreadedSource, DestroyingBeforeTheEndDoesNotHang) {
    const std::vector<std::uint8_t> data = pattern(1'000'000);
    MemorySource inner(ob::itch::Bytes(data.data(), data.size()), 10);
    {
        ThreadedSource src(inner, 16, 2);  // the producer fills both slots and waits
        std::uint8_t b[4];
        EXPECT_EQ(src.read(b, 4), 4);
    }  // destructor stops and joins the producer
    SUCCEED();
}

TEST(ThreadedSource, ReplayThroughTheThreadEqualsADirectReplay) {
    std::vector<Msg> m;
    m.push_back(system_event('O', 1));
    m.push_back(stock_directory(13, "AAPL", 2));
    m.push_back(system_event('Q', 10));
    for (std::uint64_t i = 0; i < 500; ++i) {
        m.push_back(add_order(13, 1000 + i, i % 2 == 0 ? 'B' : 'S', 100, "AAPL",
                              i % 2 == 0 ? 1'500'000u : 1'501'000u, 20 + i));
        if (i % 3 == 0) m.push_back(executed(13, 1000 + i, 40, 21 + i));
        if (i % 5 == 0) m.push_back(del(13, 1000 + i, 22 + i));
    }
    const std::vector<std::uint8_t> data = frames(m);

    MemorySource direct_src(ob::itch::Bytes(data.data(), data.size()));
    SingleStockFilter direct("AAPL");
    const ReplayReport a = replay(direct_src, direct, ReplayOptions{});

    MemorySource inner(ob::itch::Bytes(data.data(), data.size()), 13);
    ThreadedSource threaded_src(inner, 97, 3);  // frames straddle chunk boundaries
    SingleStockFilter threaded("AAPL");
    const ReplayReport b = replay(threaded_src, threaded, ReplayOptions{});

    EXPECT_TRUE(b.complete());
    EXPECT_EQ(a.frames, b.frames);
    EXPECT_EQ(a.applied_messages, b.applied_messages);
    EXPECT_EQ(a.replay_problems, b.replay_problems);
    EXPECT_EQ(direct.book().order_count(), threaded.book().order_count());
    EXPECT_EQ(direct.stats().executed_shares_e, threaded.stats().executed_shares_e);
    EXPECT_EQ(direct.book().depth(ob::Side::Buy, 5).size(),
              threaded.book().depth(ob::Side::Buy, 5).size());
}

TEST(ThreadedSource, ASourceErrorEndsTheReplayAsASourceError) {
    const std::vector<std::uint8_t> data = frames({system_event('O', 1)}, false);
    FailingSource inner(data);
    ThreadedSource src(inner, 4, 2);
    SingleStockFilter f("AAPL");
    const ReplayReport r = replay(src, f, ReplayOptions{});
    EXPECT_EQ(r.final_status, FrameStatus::SourceError);
    EXPECT_EQ(r.source_error, "gzip read failed: test");
    EXPECT_EQ(r.frames, 1u);
}
