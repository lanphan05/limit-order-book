// Rebuilds one stock's order book from a Nasdaq TotalView-ITCH 5.0 file (stage 2).
//
//   ./build/ob_itch_replay data/12302019.NASDAQ_ITCH50.gz --ticker AAPL
//       [--limit FRAMES] [--check-every N] [--snapshot-every N] [--snapshot-csv FILE] [--depth D]
//
// Streams the file (zlib, fixed buffer), applies the ticker's A/F/E/C/X/D/U messages to an
// ob::OrderBook in feed order and reports what happened. It never matches orders: ITCH reports
// executions that already happened. Exit code: 0 if the replay was clean (no decode errors, no
// reference problems, no invariant failure, never crossed during regular hours), 2 otherwise,
// 1 on usage or open errors.

#include "orderbook/itch_replay.hpp"

#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

#include "orderbook/itch_stream.hpp"

namespace {

using namespace ob::itch;

void usage(const char* argv0) {
    std::fprintf(stderr,
                 "usage: %s FILE[.gz] --ticker SYMBOL [--limit FRAMES] [--check-every N]\n"
                 "       [--snapshot-every N] [--snapshot-csv FILE] [--depth LEVELS]\n",
                 argv0);
}

std::string clock_time(std::uint64_t ns) {
    const std::uint64_t s = ns / 1'000'000'000;
    char buf[32];
    std::snprintf(buf, sizeof buf, "%02" PRIu64 ":%02" PRIu64 ":%02" PRIu64 ".%09" PRIu64, s / 3600,
                  (s / 60) % 60, s % 60, ns % 1'000'000'000);
    return buf;
}

// Book ticks (1 tick = $0.0001) as a dollar string, without going through floating point.
std::string dollars(ob::Price ticks) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%" PRId64 ".%04" PRId64, ticks / 10'000, ticks % 10'000);
    return buf;
}

std::string optional_time(const std::optional<std::uint64_t>& ns) {
    return ns ? clock_time(*ns) : std::string("-");
}

struct FileCloser {
    void operator()(std::FILE* f) const {
        if (f != nullptr) std::fclose(f);
    }
};

void write_snapshot(std::FILE* out, const Replayer& r, std::size_t levels) {
    const auto ts = r.last_timestamp_ns();
    for (const ob::Side side : {ob::Side::Buy, ob::Side::Sell}) {
        const auto depth = r.book().depth(side, levels);
        for (std::size_t i = 0; i < depth.size(); ++i) {
            std::fprintf(out, "%" PRIu64 ",%s,%s,%zu,%" PRId64 ",%" PRIu64 ",%zu\n", ts,
                         clock_time(ts).c_str(), side == ob::Side::Buy ? "bid" : "ask", i + 1,
                         depth[i].price, depth[i].quantity, depth[i].orders);
        }
    }
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        usage(argv[0]);
        return 1;
    }
    const std::string path = argv[1];
    std::string ticker;
    std::string csv_path;
    std::size_t levels = 5;
    ReplayOptions opt;
    for (int i = 2; i < argc; ++i) {
        const bool has_value = i + 1 < argc;
        if (std::strcmp(argv[i], "--ticker") == 0 && has_value) {
            ticker = argv[++i];
        } else if (std::strcmp(argv[i], "--limit") == 0 && has_value) {
            opt.max_frames = std::strtoull(argv[++i], nullptr, 10);
        } else if (std::strcmp(argv[i], "--check-every") == 0 && has_value) {
            opt.check_every = std::strtoull(argv[++i], nullptr, 10);
        } else if (std::strcmp(argv[i], "--snapshot-every") == 0 && has_value) {
            opt.snapshot_every = std::strtoull(argv[++i], nullptr, 10);
        } else if (std::strcmp(argv[i], "--snapshot-csv") == 0 && has_value) {
            csv_path = argv[++i];
        } else if (std::strcmp(argv[i], "--depth") == 0 && has_value) {
            levels = std::strtoull(argv[++i], nullptr, 10);
        } else {
            usage(argv[0]);
            return 1;
        }
    }
    if (ticker.empty()) {
        usage(argv[0]);
        return 1;
    }

    GzipFileSource source(path);
    if (!source.is_open()) {
        std::fprintf(stderr, "error: %s\n", source.error().c_str());
        return 1;
    }

    std::unique_ptr<std::FILE, FileCloser> csv;
    if (opt.snapshot_every != 0) {
        csv.reset(csv_path.empty() ? nullptr : std::fopen(csv_path.c_str(), "w"));
        if (!csv) {
            std::fprintf(stderr, "error: --snapshot-every needs a writable --snapshot-csv FILE\n");
            return 1;
        }
        std::fprintf(csv.get(), "timestamp_ns,time,side,level,price_ticks,shares,orders\n");
        opt.on_snapshot = [&](const Replayer& r) { write_snapshot(csv.get(), r, levels); };
    }

    Replayer replayer(ticker);
    const auto t0 = std::chrono::steady_clock::now();
    const ReplayReport rep = replay(source, replayer, opt);
    const double secs =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    const ReplayStats& s = replayer.stats();
    const ob::OrderBook& book = replayer.book();

    std::printf("ITCH 5.0 replay: %s, ticker %s\n", path.c_str(), ticker.c_str());
    std::printf("  frames read            %15" PRIu64 "  (%.2f s)\n", rep.frames, secs);
    std::printf("  decode errors          %15" PRIu64 "\n", rep.decode_errors);
    if (rep.stopped_at_limit) std::printf("  stopped at --limit\n");
    if (!rep.source_error.empty()) std::printf("  SOURCE ERROR: %s\n", rep.source_error.c_str());
    if (!replayer.locate()) {
        std::printf("  %s is not in the Stock Directory\n", ticker.c_str());
        return 2;
    }
    std::printf("  stock locate           %15u\n", *replayer.locate());
    std::printf("  ticker messages        %15" PRIu64 "\n", rep.applied_messages);
    for (const char c : {'A', 'F', 'E', 'C', 'X', 'D', 'U'}) {
        std::printf("    %c %-28s %12" PRIu64 "\n", c, message_name(c),
                    s.messages[static_cast<unsigned char>(c)]);
    }

    std::printf("\nApplied to the book\n");
    std::printf("  orders added (A/F)                %12" PRIu64 "  (%" PRIu64 " shares)\n",
                s.added_orders, s.added_shares);
    std::printf("  shares executed, E                %12" PRIu64 "\n", s.executed_shares_e);
    std::printf("  shares executed, C printable      %12" PRIu64 "\n",
                s.executed_shares_c_printable);
    std::printf("  shares executed, C non-printable  %12" PRIu64 "\n",
                s.executed_shares_c_non_printable);
    std::printf("  C at a price != resting price     %12" PRIu64 "\n", s.c_price_differs);
    std::printf("  shares cancelled, X               %12" PRIu64 "\n", s.cancelled_shares);
    std::printf("  orders emptied by E/C/X           %12" PRIu64 "\n",
                s.orders_removed_by_execution_or_cancel);
    std::printf("  orders deleted, D                 %12" PRIu64 "\n", s.deleted_orders);
    std::printf("  orders replaced, U                %12" PRIu64 "\n", s.replaced_orders);

    std::printf("\nProblems (each should be 0)\n");
    std::printf("  unknown ref %" PRIu64 ", over-reduction %" PRIu64 ", zero-share reduce %" PRIu64
                ", duplicate add %" PRIu64 ", invalid add %" PRIu64 ", replace ref reused %" PRIu64
                ", symbol mismatch %" PRIu64 "\n",
                s.unknown_ref, s.over_reduction, s.zero_share_reduction, s.duplicate_add_ref,
                s.invalid_add, s.replace_ref_reused, s.symbol_mismatch);
    std::printf("  invariant checks %" PRIu64 ", failures %" PRIu64 "%s%s\n", rep.invariant_checks,
                rep.invariant_failures, rep.first_invariant_error.empty() ? "" : ": ",
                rep.first_invariant_error.c_str());

    std::printf("\nLocked / crossed book (messages after which bid == ask / bid > ask)\n");
    const char* phases[] = {"pre-market", "regular hours", "post-market"};
    for (int p = 0; p < 3; ++p) {
        std::printf("  %-14s locked %10" PRIu64 "   crossed %10" PRIu64 "\n", phases[p],
                    s.locked[p], s.crossed[p]);
    }
    std::printf("  first locked %s, first crossed %s\n", optional_time(s.first_locked_ns).c_str(),
                optional_time(s.first_crossed_ns).c_str());

    std::printf("\nBook at %s: %zu orders resting\n",
                clock_time(replayer.last_timestamp_ns()).c_str(), book.order_count());
    const auto bids = book.depth(ob::Side::Buy, levels);
    const auto asks = book.depth(ob::Side::Sell, levels);
    for (std::size_t i = 0; i < std::max(bids.size(), asks.size()); ++i) {
        std::string left = "", right = "";
        if (i < bids.size()) {
            left = std::to_string(bids[i].quantity) + " @ " + dollars(bids[i].price);
        }
        if (i < asks.size()) {
            right = dollars(asks[i].price) + " x " + std::to_string(asks[i].quantity);
        }
        std::printf("  %24s | %-24s\n", left.c_str(), right.c_str());
    }

    const bool clean = rep.decode_errors == 0 && s.problems() == 0 && rep.invariant_failures == 0 &&
                       rep.source_error.empty() &&
                       s.crossed[static_cast<int>(MarketPhase::RegularHours)] == 0;
    return clean ? 0 : 2;
}
