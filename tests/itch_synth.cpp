// ob_itch_synth: writes a synthetic, deterministic ITCH 5.0 day (raw BinaryFILE framing) for
// benchmarks and the CI performance guard (Stage 3, step 6). No market data needed.
//
//   ./build/ob_itch_synth OUT.itch [--frames N] [--stocks K] [--seed S] [--max-live L]
//
// Layout: system events (start of messages, start of system hours, start of market hours),
// one stock directory entry per stock (SYN0, SYN1, ...), an opening book of L orders per stock
// (both sides, every price used later), then N order messages between 09:30 and 16:00, then
// the closing system events. Stock 0 (SYN0) gets about a tenth of the order
// flow, the rest is spread evenly. Order flow per message: add ('A', or 'F' one time in 8),
// delete, partial cancel, execution or replace, at 1 to 16 cents from a fixed mid (bids below,
// asks above, so books never cross). Each stock holds at most L live orders, so after the
// opening book no book grows: the CI allocation guard relies on that.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

#include "itch_fixtures.hpp"

namespace {

using namespace itch_fixtures;

struct Live {
    std::uint64_t ref;
    std::uint32_t shares;
    char side;
};

struct Stock {
    std::string symbol;
    std::uint16_t locate;
    std::uint32_t mid;  // price in 1/10,000 dollars
    std::vector<Live> live;
};

[[noreturn]] void usage(const char* argv0, int code) {
    std::fprintf(code == 0 ? stdout : stderr,
                 "usage: %s OUT.itch [--frames N] [--stocks K] [--seed S] [--max-live L]\n"
                 "  --frames N    order messages to write (default 2000000)\n"
                 "  --stocks K    number of stocks, SYN0 .. SYN<K-1> (default 200)\n"
                 "  --seed S      mt19937_64 seed (default 1)\n"
                 "  --max-live L  live orders per stock at most (default 400)\n",
                 argv0);
    std::exit(code);
}

std::uint64_t number(const char* flag, const char* v) {
    char* end = nullptr;
    const unsigned long long n = std::strtoull(v, &end, 10);
    if (end == v || *end != '\0' || n == 0) {
        std::fprintf(stderr, "error: %s needs a positive number\n", flag);
        std::exit(1);
    }
    return n;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2 || argv[1][0] == '-') usage(argv[0], argc < 2 ? 1 : 0);
    const char* out_path = argv[1];
    std::uint64_t n_frames = 2'000'000, stocks = 200, seed = 1, max_live = 400;
    for (int i = 2; i < argc; ++i) {
        const char* a = argv[i];
        if (i + 1 >= argc) usage(argv[0], 1);
        if (std::strcmp(a, "--frames") == 0) n_frames = number(a, argv[++i]);
        else if (std::strcmp(a, "--stocks") == 0) stocks = number(a, argv[++i]);
        else if (std::strcmp(a, "--seed") == 0) seed = number(a, argv[++i]);
        else if (std::strcmp(a, "--max-live") == 0) max_live = number(a, argv[++i]);
        else usage(argv[0], 1);
    }
    if (stocks > 60000) {
        std::fprintf(stderr, "error: --stocks must be at most 60000\n");
        return 1;
    }

    std::FILE* out = std::fopen(out_path, "wb");
    if (out == nullptr) {
        std::perror(out_path);
        return 1;
    }
    std::vector<Msg> batch;
    auto flush = [&](bool end) {
        const std::vector<std::uint8_t> bytes = frames(batch, end);
        if (std::fwrite(bytes.data(), 1, bytes.size(), out) != bytes.size()) {
            std::perror(out_path);
            std::exit(1);
        }
        batch.clear();
    };

    const std::uint64_t ns = 1'000'000'000ULL;
    const std::uint64_t open = (9 * 3600 + 30 * 60) * ns;
    const std::uint64_t close = 16 * 3600 * ns;
    batch.push_back(system_event('O', 3 * 3600 * ns));
    batch.push_back(system_event('S', 4 * 3600 * ns));

    std::mt19937_64 rng(seed);
    std::vector<Stock> book(stocks);
    for (std::uint64_t s = 0; s < stocks; ++s) {
        Stock& st = book[s];
        st.symbol = "SYN" + std::to_string(s);
        st.locate = static_cast<std::uint16_t>(s + 1);
        st.mid = static_cast<std::uint32_t>(100'000 + (rng() % 2'000) * 1'000);  // $10 .. $210
        st.live.reserve(max_live);
        batch.push_back(stock_directory(st.locate, st.symbol, 5 * 3600 * ns + s));
    }
    batch.push_back(system_event('Q', open));

    // Opening books: every stock starts full, with orders at every price it will ever use on
    // both sides, so each book reaches its working size before the random flow begins.
    std::uint64_t next_ref = 1;
    for (Stock& st : book) {
        for (std::uint64_t k = 0; k < max_live; ++k) {
            const char side = k % 2 == 0 ? 'B' : 'S';
            const auto ticks = static_cast<std::uint32_t>(1 + (k / 2) % 16) * 100;
            const std::uint32_t price = side == 'B' ? st.mid - ticks : st.mid + ticks;
            const std::uint64_t ref = next_ref++;
            batch.push_back(add_order(st.locate, ref, side, 100, st.symbol, price, open));
            st.live.push_back({ref, 100, side});
        }
        if (batch.size() >= 65'536) flush(false);
    }

    std::uniform_int_distribution<int> pct(0, 99);
    for (std::uint64_t i = 0; i < n_frames; ++i) {
        const std::uint64_t ts = open + (close - open) / n_frames * i;
        Stock& st = pct(rng) < 10 || stocks == 1 ? book[0] : book[1 + rng() % (stocks - 1)];
        const int roll = pct(rng);
        const bool must_add = st.live.size() < 8;
        const bool must_remove = st.live.size() >= max_live;
        if (must_add || (!must_remove && roll < 45)) {
            const char side = (rng() & 1) != 0 ? 'B' : 'S';
            const auto ticks = static_cast<std::uint32_t>(1 + rng() % 16) * 100;  // 1 to 16 cents
            const std::uint32_t price = side == 'B' ? st.mid - ticks : st.mid + ticks;
            const auto shares = static_cast<std::uint32_t>(100 * (1 + rng() % 10));
            const std::uint64_t ref = next_ref++;
            if (roll % 8 == 0) {
                batch.push_back(add_order_mpid(st.locate, ref, side, shares, st.symbol, price,
                                               "SYNM", ts));
            } else {
                batch.push_back(add_order(st.locate, ref, side, shares, st.symbol, price, ts));
            }
            st.live.push_back({ref, shares, side});
        } else {
            const std::size_t k = rng() % st.live.size();
            Live& o = st.live[k];
            auto remove = [&] {
                st.live[k] = st.live.back();
                st.live.pop_back();
            };
            if (roll < 75 || o.shares <= 100) {
                batch.push_back(del(st.locate, o.ref, ts));
                remove();
            } else if (roll < 83) {
                batch.push_back(cancel(st.locate, o.ref, 100, ts));
                o.shares -= 100;
            } else if (roll < 91) {
                batch.push_back(executed(st.locate, o.ref, 100, ts));
                o.shares -= 100;
            } else {
                const auto ticks = static_cast<std::uint32_t>(1 + rng() % 16) * 100;
                const std::uint32_t price = o.side == 'B' ? st.mid - ticks : st.mid + ticks;
                const std::uint64_t ref = next_ref++;
                batch.push_back(replace(st.locate, o.ref, ref, o.shares, price, ts));
                o.ref = ref;
            }
        }
        if (batch.size() >= 65'536) flush(false);
    }
    batch.push_back(system_event('M', close));
    batch.push_back(system_event('E', close + 4 * 3600 * ns));
    batch.push_back(system_event('C', close + 4 * 3600 * ns + 1));
    flush(true);
    if (std::fclose(out) != 0) {
        std::perror(out_path);
        return 1;
    }
    std::printf("wrote %s: %llu stocks, %llu order messages, seed %llu\n", out_path,
                static_cast<unsigned long long>(stocks), static_cast<unsigned long long>(n_frames),
                static_cast<unsigned long long>(seed));
    return 0;
}
