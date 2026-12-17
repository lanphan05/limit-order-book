// Counts the messages in a Nasdaq TotalView-ITCH 5.0 file, streaming it from disk.
//
//   ./build/ob_itch_stats data/12302019.NASDAQ_ITCH50.gz [--ticker AAPL] [--limit N]
//
// The file is decompressed incrementally (zlib) and split into BinaryFILE frames in a fixed
// 1 MiB buffer, so memory use does not grow with the file. Exit code: 0 if the file decoded
// cleanly, 2 if anything was truncated, malformed, unsupported or out of order, 1 on usage or
// open errors.

#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

#include "orderbook/itch.hpp"
#include "orderbook/itch_stats.hpp"
#include "orderbook/itch_stream.hpp"

namespace {

using namespace ob::itch;

void usage(const char* argv0) {
    std::fprintf(stderr, "usage: %s FILE[.gz] [--ticker SYMBOL] [--limit FRAMES]\n", argv0);
}

const char* frame_status_name(FrameStatus s) {
    switch (s) {
        case FrameStatus::Frame: return "frame";
        case FrameStatus::EndOfSession: return "end of session";
        case FrameStatus::EndOfStream: return "clean end of stream";
        case FrameStatus::TruncatedLength: return "TRUNCATED length prefix at end of stream";
        case FrameStatus::TruncatedPayload: return "TRUNCATED payload at end of stream";
        case FrameStatus::SourceError: return "SOURCE ERROR";
    }
    return "?";
}

std::string clock_time(std::uint64_t ns) {
    const std::uint64_t s = ns / 1'000'000'000;
    char buf[32];
    std::snprintf(buf, sizeof buf, "%02" PRIu64 ":%02" PRIu64 ":%02" PRIu64 ".%09" PRIu64,
                  s / 3600, (s / 60) % 60, s % 60, ns % 1'000'000'000);
    return buf;
}

std::string type_label(std::size_t t) {
    char buf[8];
    if (t >= 0x20 && t < 0x7f) {
        std::snprintf(buf, sizeof buf, "'%c'", static_cast<char>(t));
    } else {
        std::snprintf(buf, sizeof buf, "0x%02zx", t);
    }
    return buf;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        usage(argv[0]);
        return 1;
    }
    const std::string path = argv[1];
    ScanOptions opt;
    for (int i = 2; i < argc; ++i) {
        if (std::strcmp(argv[i], "--ticker") == 0 && i + 1 < argc) {
            opt.ticker = argv[++i];
        } else if (std::strcmp(argv[i], "--limit") == 0 && i + 1 < argc) {
            opt.max_frames = std::strtoull(argv[++i], nullptr, 10);
        } else {
            usage(argv[0]);
            return 1;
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

    const auto t0 = std::chrono::steady_clock::now();
    const ScanReport r = scan(source, opt);
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

    std::printf("ITCH 5.0 message counts: %s\n", path.c_str());
    std::printf("  frames read          %15" PRIu64 "\n", r.frames);
    std::printf("  decompressed bytes   %15" PRIu64 "\n", r.bytes_consumed);
    std::printf("  wall time            %15.2f s  (%.0f MB/s decompressed, %.1f M msgs/s)\n", secs,
                static_cast<double>(r.bytes_consumed) / 1e6 / secs,
                static_cast<double>(r.frames) / 1e6 / secs);
    if (r.frames > 0) {
        std::printf("  first / last time    %s / %s\n", clock_time(r.first_timestamp_ns).c_str(),
                    clock_time(r.last_timestamp_ns).c_str());
    }

    std::printf("\n  %-5s %-30s %8s %15s %10s %10s\n", "type", "name", "spec len", "decoded",
                "truncated", "malformed");
    for (std::size_t t = 0; t < 256; ++t) {
        if (r.decoded[t] + r.truncated[t] + r.malformed[t] == 0) continue;
        const char c = static_cast<char>(t);
        std::printf("  %-5s %-30s %8zu %15" PRIu64 " %10" PRIu64 " %10" PRIu64 "\n",
                    type_label(t).c_str(), message_name(c), message_length(c).value_or(0),
                    r.decoded[t], r.truncated[t], r.malformed[t]);
    }
    std::printf("  %-5s %-30s %8s %15" PRIu64 " %10" PRIu64 " %10" PRIu64 "\n", "", "total", "",
                r.total(r.decoded), r.total(r.truncated), r.total(r.malformed));

    std::printf("\nProblems (each should be 0 on a complete, valid file)\n");
    std::printf("  truncated messages (shorter than spec)   %" PRIu64 "\n", r.total(r.truncated));
    std::printf("  malformed messages (too long / bad field) %" PRIu64 "\n", r.total(r.malformed));
    std::printf("  unsupported messages (type not in spec)  %" PRIu64 "\n", r.total(r.unsupported));
    for (std::size_t t = 0; t < 256; ++t) {
        if (r.unsupported[t] != 0) {
            std::printf("    type %s: %" PRIu64 "\n", type_label(t).c_str(), r.unsupported[t]);
        }
    }
    std::printf("  stream truncated mid-frame               %s\n", r.stream_truncated() ? "YES" : "no");
    std::printf("  timestamp regressions                    %" PRIu64 "\n", r.timestamp_regressions);
    std::printf("  frames after end-of-session marker       %" PRIu64 "\n",
                r.frames_after_end_of_session);
    std::printf("  duplicate Stock Directory symbols        %" PRIu64 "\n",
                r.duplicate_directory_symbols);
    std::printf("  conflicting Stock Directory entries      %" PRIu64 "\n",
                r.conflicting_directory_entries);
    std::printf("  invalid Stock Directory entries          %" PRIu64 "\n",
                r.invalid_directory_symbols);

    std::printf("\nStream\n");
    std::printf("  stopped because        %s%s\n",
                r.stopped_at_limit ? "--limit reached" : frame_status_name(r.final_status),
                r.source_error.empty() ? "" : (": " + r.source_error).c_str());
    std::printf("  end-of-session marker  %s\n", r.end_of_session_seen
                                                     ? "seen (zero-length BinaryFILE message)"
                                                     : "NOT seen (file may be incomplete)");
    std::printf("  stock directory        %zu symbols\n", r.directory.size());

    const TickerStats& tk = r.ticker;
    if (!opt.ticker.empty()) {
        std::printf("\nTicker %s\n", opt.ticker.c_str());
        if (!tk.found) {
            std::printf("  not in the Stock Directory\n");
        } else {
            const StockDirectory& d = tk.directory;
            std::printf("  stock locate           %u\n", tk.locate);
            std::printf("  market category        %c   round lot %u   ETP %c   LULD tier %c\n",
                        d.market_category, d.round_lot_size, d.etp_flag,
                        d.luld_reference_price_tier);
            for (const char c : {'A', 'F', 'E', 'C', 'X', 'D', 'U', 'P', 'Q', 'H', 'I'}) {
                const auto n = tk.messages[static_cast<unsigned char>(c)];
                std::printf("  %c %-28s %12" PRIu64 "\n", c, message_name(c), n);
            }
            std::printf("  shares added (A/F)                %15" PRIu64 "\n", tk.added_shares);
            std::printf("  shares executed, E                %15" PRIu64 "\n", tk.executed_shares_e);
            std::printf("  shares executed, C printable      %15" PRIu64 "  (%" PRIu64 " msgs)\n",
                        tk.executed_shares_c_printable, tk.c_printable);
            std::printf("  shares executed, C non-printable  %15" PRIu64 "  (%" PRIu64 " msgs)\n",
                        tk.executed_shares_c_non_printable, tk.c_non_printable);
            std::printf("  shares cancelled, X               %15" PRIu64 "\n", tk.cancelled_shares);
            std::printf("  order-ref check: unknown ref %" PRIu64 ", over-reduction %" PRIu64
                        ", duplicate add %" PRIu64 ", replace ref reused %" PRIu64 "\n",
                        tk.unknown_ref, tk.over_reduction, tk.duplicate_add_ref,
                        tk.replace_ref_reused);
            std::printf("  live at end            %" PRIu64 " orders, %" PRIu64 " shares\n",
                        tk.live_orders_at_end, tk.live_shares_at_end);
        }
    }

    const bool clean = r.total(r.truncated) == 0 && r.total(r.malformed) == 0 &&
                       r.total(r.unsupported) == 0 && !r.stream_truncated() &&
                       r.final_status != FrameStatus::SourceError && r.timestamp_regressions == 0 &&
                       r.invalid_directory_symbols == 0 && r.conflicting_directory_entries == 0;
    return clean ? 0 : 2;
}
