// Lists the Stock Directory of a Nasdaq TotalView-ITCH 5.0 file: symbol -> stock locate.
//
//   ./build/ob_itch_directory FILE[.gz] [SYMBOL ...] [--csv FILE] [--full-day]
//
// Stock locate codes are assigned per trading day, so they must be read from the file being
// replayed, never copied from another day. Nasdaq sends a Stock Directory ('R') message for
// every listed security before the market opens, so by default this stops at System Event 'Q'
// (market open) instead of decompressing the whole day; --full-day also catches securities
// listed intraday.
//
// With SYMBOLs: prints each one's locate (or "not found"). Without: prints a summary.
// --csv writes every entry. Exit code 0, 3 if a requested symbol is missing, 1 on errors.

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "orderbook/itch.hpp"
#include "orderbook/itch_replay.hpp"
#include "orderbook/itch_stats.hpp"
#include "orderbook/itch_stream.hpp"

namespace {

using namespace ob::itch;

std::string clock_time(std::uint64_t ns) {
    const std::uint64_t s = ns / 1'000'000'000;
    char buf[32];
    std::snprintf(buf, sizeof buf, "%02" PRIu64 ":%02" PRIu64 ":%02" PRIu64 ".%09" PRIu64, s / 3600,
                  (s / 60) % 60, s % 60, ns % 1'000'000'000);
    return buf;
}

void usage(const char* argv0) {
    std::fprintf(stderr, "usage: %s FILE[.gz] [SYMBOL ...] [--csv FILE] [--full-day]\n", argv0);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        usage(argv[0]);
        return 1;
    }
    const std::string path = argv[1];
    std::vector<std::string> wanted;
    std::string csv_path;
    bool full_day = false;
    for (int i = 2; i < argc; ++i) {
        if (std::strcmp(argv[i], "--csv") == 0 && i + 1 < argc) {
            csv_path = argv[++i];
        } else if (std::strcmp(argv[i], "--full-day") == 0) {
            full_day = true;
        } else if (argv[i][0] == '-') {
            usage(argv[0]);
            return 1;
        } else {
            const auto t = normalize_ticker(argv[i]);
            if (!t) {
                std::fprintf(stderr, "error: \"%s\" is not a valid ITCH symbol\n", argv[i]);
                return 1;
            }
            wanted.push_back(*t);
        }
    }

    // Reads .gz files through zlib and already decompressed files directly (by content).
    std::string open_error;
    const std::unique_ptr<ByteSource> input = open_itch_file(path, open_error);
    if (!input) {
        std::fprintf(stderr, "error: %s\n", open_error.c_str());
        return 1;
    }
    ByteSource& source = *input;

    FrameReader reader(source);
    SymbolDirectory index;
    std::vector<StockDirectory> entries;  // in feed order
    std::uint64_t frames = 0, duplicates = 0, invalid = 0, last_ts = 0;
    bool open_seen = false;
    Message msg;
    Bytes payload;
    while (true) {
        const FrameStatus fs = reader.next(payload);
        if (fs == FrameStatus::EndOfSession) continue;
        if (fs != FrameStatus::Frame) {
            if (fs == FrameStatus::SourceError) {
                std::fprintf(stderr, "error: %s\n", source.error().c_str());
                return 1;
            }
            break;
        }
        ++frames;
        if (decode(payload, msg).status != DecodeStatus::Ok) continue;
        if (const auto* d = std::get_if<StockDirectory>(&msg)) {
            last_ts = d->header.timestamp_ns;
            using R = SymbolDirectory::RegisterResult;
            const R result = index.add(*d);
            switch (result) {
                case R::Added:
                    entries.push_back(*d);
                    break;
                case R::AlreadyRegistered:
                    ++duplicates;
                    break;
                default:  // conflicts and invalid entries
                    ++invalid;
                    if (invalid <= 5) {
                        std::fprintf(stderr, "warning: locate %u, Stock field \"%.8s\": %s\n",
                                     d->header.stock_locate, d->stock.data(),
                                     register_result_name(result));
                    }
                    break;
            }
        } else if (const auto* s = std::get_if<SystemEvent>(&msg)) {
            if (s->event_code == 'Q') {
                open_seen = true;
                if (!full_day) break;
            }
        }
    }

    std::printf("Stock Directory of %s\n", path.c_str());
    std::printf("  %zu symbols from %" PRIu64 " frames (%s), last entry at %s, duplicates %" PRIu64
                ", rejected (conflict or invalid) %" PRIu64 "\n",
                entries.size(), frames,
                full_day ? "whole file" : (open_seen ? "up to the market open" : "whole file"),
                clock_time(last_ts).c_str(), duplicates, invalid);
    if (!entries.empty()) {
        const auto [lo, hi] = std::minmax_element(
            entries.begin(), entries.end(), [](const StockDirectory& a, const StockDirectory& b) {
                return a.header.stock_locate < b.header.stock_locate;
            });
        std::printf("  locate range %u .. %u\n", lo->header.stock_locate, hi->header.stock_locate);
    }

    int rc = 0;
    if (!wanted.empty()) {
        std::printf("\n  %-8s %6s  %-8s %-9s %s\n", "symbol", "locate", "category", "round lot",
                    "raw Stock field");
        for (const auto& w : wanted) {
            const auto it = std::find_if(entries.begin(), entries.end(), [&](const auto& d) {
                return normalize_symbol(d.stock).symbol == w;
            });
            if (it == entries.end()) {
                std::printf("  %-8s not found\n", w.c_str());
                rc = 3;
                continue;
            }
            std::printf("  %-8s %6u  %-8c %9u \"%.8s\"\n", w.c_str(), it->header.stock_locate,
                        it->market_category, it->round_lot_size, it->stock.data());
        }
    }

    if (!csv_path.empty()) {
        std::unique_ptr<std::FILE, int (*)(std::FILE*)> out(std::fopen(csv_path.c_str(), "w"),
                                                            &std::fclose);
        if (!out) {
            std::fprintf(stderr, "error: cannot write %s\n", csv_path.c_str());
            return 1;
        }
        std::fprintf(out.get(),
                     "symbol,stock_locate,market_category,financial_status,"
                     "round_lot_size,etp_flag,timestamp_ns\n");
        for (const auto& d : entries) {
            std::fprintf(out.get(), "%.*s,%u,%c,%c,%u,%c,%" PRIu64 "\n",
                         static_cast<int>(normalize_symbol(d.stock).symbol.size()), d.stock.data(),
                         d.header.stock_locate, d.market_category, d.financial_status,
                         d.round_lot_size, d.etp_flag, d.header.timestamp_ns);
        }
        std::printf("\n  wrote %zu entries to %s\n", entries.size(), csv_path.c_str());
    }
    return rc;
}
