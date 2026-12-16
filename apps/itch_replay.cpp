// Rebuilds order books from a Nasdaq TotalView-ITCH 5.0 file (stage 2).
//
//   One ticker (any symbol in the file's Stock Directory):
//     ./build/ob_itch_replay FILE.gz --ticker AAPL [--limit FRAMES] [--check-every N]
//         [--snapshot-every N --snapshot-csv FILE] [--depth D] [--stop-at-open]
//   Every stock, one independent book each:
//     ./build/ob_itch_replay FILE.gz --all-symbols [--limit FRAMES] [--check-every N]
//         [--summary-csv FILE] [--top N]
//
// The ticker is resolved to its stock locate from the file's own Stock Directory ('R')
// messages; nothing is hard-coded. Only messages with that locate touch the book. A ticker not
// in the feed is reported once the whole feed has been read (no directory message can follow),
// with exit code 3; --stop-at-open gives up at the market open instead. Replay never matches:
// ITCH reports executions that already happened.
//
// Exit code: 0 clean; 2 replay problems (decode errors, reference problems, invariant failure,
// crossed during regular hours, or the feed ended early); 3 the ticker could not be resolved
// from the feed's Stock Directory; 1 usage or open errors.

#include "orderbook/itch_replay.hpp"

#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "orderbook/itch_stream.hpp"

namespace {

using namespace ob::itch;

void usage(const char* argv0) {
    std::fprintf(stderr,
                 "usage: %s FILE[.gz] --ticker SYMBOL [--limit FRAMES] [--check-every N]\n"
                 "           [--snapshot-every N --snapshot-csv FILE] [--depth LEVELS]\n"
                 "           [--stop-at-open]\n"
                 "       %s FILE[.gz] --all-symbols [--limit FRAMES] [--check-every N]\n"
                 "           [--summary-csv FILE] [--top N]\n",
                 argv0, argv0);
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
using File = std::unique_ptr<std::FILE, FileCloser>;

void write_snapshot(std::FILE* out, const SingleStockFilter& r, std::size_t levels,
                    std::vector<ob::OrderBook::LevelSummary>& buf) {
    const auto ts = r.last_timestamp_ns();
    for (const ob::Side side : {ob::Side::Buy, ob::Side::Sell}) {
        r.book().depth(side, levels, buf);
        for (std::size_t i = 0; i < buf.size(); ++i) {
            std::fprintf(out, "%" PRIu64 ",%s,%s,%zu,%" PRId64 ",%" PRIu64 ",%zu\n", ts,
                         clock_time(ts).c_str(), side == ob::Side::Buy ? "bid" : "ask", i + 1,
                         buf[i].price, buf[i].quantity, buf[i].orders);
        }
    }
}

std::uint64_t total_messages(const ReplayStats& s) {
    std::uint64_t n = 0;
    for (const auto c : s.messages) n += c;
    return n;
}

void print_report_header(const std::string& path, const ReplayReport& rep, double secs) {
    std::printf("  frames read            %15" PRIu64 "  (%.2f s)\n", rep.frames, secs);
    std::printf("  decode errors          %15" PRIu64 "\n", rep.decode_errors);
    if (rep.stopped_at_limit) std::printf("  stopped at --limit\n");
    if (!rep.source_error.empty()) std::printf("  SOURCE ERROR: %s\n", rep.source_error.c_str());
    (void)path;
}

void print_invariants(const ReplayReport& rep) {
    std::printf("  invariant checks %" PRIu64 ", failures %" PRIu64 "%s%s\n", rep.invariant_checks,
                rep.invariant_failures, rep.first_invariant_error.empty() ? "" : ": ",
                rep.first_invariant_error.c_str());
}

const char* kPhases[] = {"pre-market", "regular hours", "post-market"};
constexpr int kRegular = static_cast<int>(MarketPhase::RegularHours);

// The requested ticker never got a Stock Directory entry. Say why the search ended, so a missing
// symbol is never confused with a file that ended early. Returns the exit code.
int report_unresolved(const std::string& ticker, const SingleStockFilter& replayer,
                      const ReplayReport& rep) {
    const std::size_t known = replayer.directory().size();
    int code = 3;
    if (!rep.source_error.empty() || rep.final_status == FrameStatus::TruncatedLength ||
        rep.final_status == FrameStatus::TruncatedPayload) {
        std::fprintf(stderr,
                     "error: ticker %s could not be resolved: the feed ended early (%s) after "
                     "%" PRIu64 " frames and %zu directory entries\n",
                     ticker.c_str(),
                     rep.source_error.empty() ? "truncated frame" : rep.source_error.c_str(),
                     rep.frames, known);
        code = 2;
    } else if (rep.stopped_at_limit) {
        std::fprintf(stderr,
                     "error: ticker %s was not in the first %" PRIu64
                     " frames (--limit); %zu directory entries seen so far, more may follow\n",
                     ticker.c_str(), rep.frames, known);
    } else if (rep.stopped_early) {
        std::fprintf(stderr,
                     "error: ticker %s had no Stock Directory entry by the market open at %s "
                     "(%zu symbols); stopped there because of --stop-at-open\n",
                     ticker.c_str(), clock_time(replayer.last_timestamp_ns()).c_str(), known);
    } else {
        std::fprintf(stderr,
                     "error: ticker %s is not in this feed: none of its %zu Stock Directory "
                     "entries (whole file read) names it\n",
                     ticker.c_str(), known);
    }
    const auto similar = replayer.directory().suggest(ticker, 10);
    if (!similar.empty()) {
        std::fprintf(stderr, "  symbols starting with \"%.2s\":", ticker.c_str());
        for (const auto& sym : similar) std::fprintf(stderr, " %s", sym.c_str());
        std::fprintf(stderr, "\n");
    }
    return code;
}

// ------------------------------------------------------------------------------------------
// --ticker
// ------------------------------------------------------------------------------------------
int run_single(const std::string& path, ByteSource& source, const std::string& ticker,
               ReplayOptions opt, const std::string& csv_path, std::size_t levels,
               bool stop_at_open) {
    // The ticker is stored as given (normalised) and resolved to its stock locate when its
    // Stock Directory message arrives; from then on every message is matched by that cached
    // 16-bit locate, never by string.
    SingleStockFilter replayer(ticker);
    // A ticker is only reported missing once no more directory messages can arrive: at the end
    // of the feed. Directory messages normally all precede the open, but a stock listed during
    // the day gets its entry later, so stopping at the open is opt-in (--stop-at-open).
    if (stop_at_open) {
        opt.stop_if = [&] {
            return !replayer.locate() && replayer.phase() != MarketPhase::PreMarket;
        };
    }

    File csv;
    std::vector<ob::OrderBook::LevelSummary> depth_buf;
    depth_buf.reserve(levels);
    if (opt.snapshot_every != 0) {
        csv.reset(csv_path.empty() ? nullptr : std::fopen(csv_path.c_str(), "w"));
        if (!csv) {
            std::fprintf(stderr, "error: --snapshot-every needs a writable --snapshot-csv FILE\n");
            return 1;
        }
        std::fprintf(csv.get(), "timestamp_ns,time,side,level,price_ticks,shares,orders\n");
        opt.on_snapshot = [&] { write_snapshot(csv.get(), replayer, levels, depth_buf); };
    }

    const auto t0 = std::chrono::steady_clock::now();
    const ReplayReport rep = replay(source, replayer, opt);
    const double secs =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

    std::printf("ITCH 5.0 replay: %s, ticker %s\n", path.c_str(), ticker.c_str());
    print_report_header(path, rep, secs);
    if (!replayer.locate()) return report_unresolved(ticker, replayer, rep);

    const ReplayStats& s = replayer.stats();
    const ob::OrderBook& book = replayer.book();
    std::printf("  stock locate           %15u  (from the Stock Directory)\n", *replayer.locate());
    std::printf("  invalid directory symbols %12" PRIu64 "\n",
                replayer.invalid_directory_symbols());
    std::printf("  ticker messages        %15" PRIu64 "\n", rep.applied_messages);
    std::printf("  other stocks' messages %15" PRIu64 "  (skipped)\n",
                replayer.other_stock_messages());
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

    std::printf("\nMarket state\n");
    std::printf("  system events         ");
    for (const auto& e : replayer.feed().system_events()) {
        std::printf(" %c@%s", e.code, clock_time(e.timestamp_ns).substr(0, 8).c_str());
    }
    std::printf("\n  trading actions (H) %" PRIu64 ": halts %" PRIu64 ", pauses %" PRIu64
                ", quotation-only %" PRIu64 ", resumes %" PRIu64 ", final state %c\n",
                s.trading_actions, s.halts, s.pauses, s.quotation_only, s.resumes,
                replayer.trading_state() != 0 ? replayer.trading_state() : '-');
    std::printf("  executions while halted/paused %" PRIu64 "\n", s.executions_while_halted);
    std::printf("  held before the directory entry: applied %" PRIu64
                ", other stocks dropped %" PRIu64 ", still held %zu, overflow %" PRIu64 "\n",
                s.applied_from_pending, replayer.pending_discarded(), replayer.pending().held(),
                replayer.pending().overflow());

    std::printf("\nProblems (each should be 0)\n");
    std::printf("  unknown ref %" PRIu64 ", over-reduction %" PRIu64 ", zero-share reduce %" PRIu64
                ", duplicate add %" PRIu64 ", invalid add %" PRIu64 ", replace ref reused %" PRIu64
                ", symbol mismatch %" PRIu64 "\n",
                s.unknown_ref, s.over_reduction, s.zero_share_reduction, s.duplicate_add_ref,
                s.invalid_add, s.replace_ref_reused, s.symbol_mismatch);
    print_invariants(rep);

    std::printf("\nLocked / crossed book (messages after which bid == ask / bid > ask)\n");
    for (int p = 0; p < 3; ++p) {
        std::printf("  %-14s locked %10" PRIu64 "   crossed %10" PRIu64 "\n", kPhases[p],
                    s.locked[p], s.crossed[p]);
    }
    std::printf("  first locked %s, first crossed %s\n", optional_time(s.first_locked_ns).c_str(),
                optional_time(s.first_crossed_ns).c_str());

    std::printf("\nBook at %s: %zu orders resting\n",
                clock_time(replayer.last_timestamp_ns()).c_str(), book.order_count());
    const auto bids = book.depth(ob::Side::Buy, levels);
    const auto asks = book.depth(ob::Side::Sell, levels);
    for (std::size_t i = 0; i < std::max(bids.size(), asks.size()); ++i) {
        std::string left, right;
        if (i < bids.size()) {
            left = std::to_string(bids[i].quantity) + " @ " + dollars(bids[i].price);
        }
        if (i < asks.size()) {
            right = dollars(asks[i].price) + " x " + std::to_string(asks[i].quantity);
        }
        std::printf("  %24s | %-24s\n", left.c_str(), right.c_str());
    }

    const bool clean = rep.decode_errors == 0 && s.problems() == 0 && rep.invariant_failures == 0 &&
                       rep.source_error.empty() && s.crossed[kRegular] == 0 &&
                       replayer.pending().overflow() == 0;
    return clean ? 0 : 2;
}

// ------------------------------------------------------------------------------------------
// --all-symbols
// ------------------------------------------------------------------------------------------
int run_all(const std::string& path, ByteSource& source, const ReplayOptions& opt,
            const std::string& summary_path, std::size_t top) {
    AllStocksFilter multi;
    const auto t0 = std::chrono::steady_clock::now();
    const ReplayReport rep = replay(source, multi, opt);
    const double secs =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

    std::printf("ITCH 5.0 replay: %s, all symbols (one book per stock locate)\n", path.c_str());
    print_report_header(path, rep, secs);
    std::printf("  symbols (books)        %15zu\n", multi.symbol_count());
    std::printf("  stock messages applied %15" PRIu64 "\n", rep.applied_messages);
    std::printf("  held for a locate with no entry yet: %zu still held, %" PRIu64 " overflow\n",
                multi.pending().held(), multi.pending().overflow());
    std::printf("  messages for a locate with no directory entry %" PRIu64
                ", duplicate locate entries %" PRIu64 ", invalid symbols %" PRIu64 "\n",
                multi.unregistered_locate_messages(), multi.duplicate_locate_entries(),
                multi.invalid_directory_symbols());

    ReplayStats sum;
    std::uint64_t books_with_problems = 0, books_crossed_regular = 0, books_left_open = 0;
    std::uint64_t orders_left = 0;
    struct Row {
        const ReplayEngine* book;
        std::uint64_t messages;
    };
    std::vector<Row> rows;
    multi.for_each([&](const ReplayEngine& b) {
        const ReplayStats& s = b.stats();
        for (std::size_t t = 0; t < s.messages.size(); ++t) sum.messages[t] += s.messages[t];
        sum.added_orders += s.added_orders;
        sum.unknown_ref += s.unknown_ref;
        sum.over_reduction += s.over_reduction;
        sum.zero_share_reduction += s.zero_share_reduction;
        sum.duplicate_add_ref += s.duplicate_add_ref;
        sum.invalid_add += s.invalid_add;
        sum.replace_ref_reused += s.replace_ref_reused;
        sum.symbol_mismatch += s.symbol_mismatch;
        for (int p = 0; p < 3; ++p) {
            sum.locked[p] += s.locked[p];
            sum.crossed[p] += s.crossed[p];
        }
        if (s.problems() != 0) ++books_with_problems;
        if (s.crossed[kRegular] != 0) ++books_crossed_regular;
        if (b.book().order_count() != 0) ++books_left_open;
        orders_left += b.book().order_count();
        rows.push_back({&b, total_messages(s)});
    });

    for (const char c : {'A', 'F', 'E', 'C', 'X', 'D', 'U'}) {
        std::printf("    %c %-28s %12" PRIu64 "\n", c, message_name(c),
                    sum.messages[static_cast<unsigned char>(c)]);
    }
    std::printf("\nProblems, all books (each should be 0)\n");
    std::printf("  unknown ref %" PRIu64 ", over-reduction %" PRIu64 ", zero-share reduce %" PRIu64
                ", duplicate add %" PRIu64 ", invalid add %" PRIu64 ", replace ref reused %" PRIu64
                ", symbol mismatch %" PRIu64 "\n",
                sum.unknown_ref, sum.over_reduction, sum.zero_share_reduction,
                sum.duplicate_add_ref, sum.invalid_add, sum.replace_ref_reused,
                sum.symbol_mismatch);
    std::printf("  books with any problem %" PRIu64 "\n", books_with_problems);
    print_invariants(rep);
    std::printf(
        "\nLocked / crossed (message count summed over books; books crossed in regular "
        "hours: %" PRIu64 ")\n",
        books_crossed_regular);
    for (int p = 0; p < 3; ++p) {
        std::printf("  %-14s locked %12" PRIu64 "   crossed %12" PRIu64 "\n", kPhases[p],
                    sum.locked[p], sum.crossed[p]);
    }
    std::printf("\nAt %s: %" PRIu64 " orders resting in %" PRIu64 " books\n",
                clock_time(multi.last_timestamp_ns()).c_str(), orders_left, books_left_open);

    std::sort(rows.begin(), rows.end(),
              [](const Row& a, const Row& b) { return a.messages > b.messages; });
    std::printf("\nBusiest %zu symbols\n  %-8s %6s %12s %10s %10s\n", std::min(top, rows.size()),
                "symbol", "locate", "messages", "problems", "resting");
    for (std::size_t i = 0; i < std::min(top, rows.size()); ++i) {
        const ReplayEngine& b = *rows[i].book;
        std::printf("  %-8s %6u %12" PRIu64 " %10" PRIu64 " %10zu\n", b.symbol().c_str(),
                    b.locate(), rows[i].messages, b.stats().problems(), b.book().order_count());
    }

    if (!summary_path.empty()) {
        File out(std::fopen(summary_path.c_str(), "w"));
        if (!out) {
            std::fprintf(stderr, "error: cannot write %s\n", summary_path.c_str());
            return 1;
        }
        std::fprintf(out.get(),
                     "symbol,locate,messages,adds,unknown_ref,over_reduction,duplicate_add,"
                     "locked_regular,crossed_regular,resting_orders,best_bid,best_ask\n");
        multi.for_each([&](const ReplayEngine& b) {
            const ReplayStats& s = b.stats();
            const auto bid = b.book().best_bid();
            const auto ask = b.book().best_ask();
            std::fprintf(out.get(),
                         "%s,%u,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
                         ",%" PRIu64 ",%" PRIu64 ",%zu,%s,%s\n",
                         b.symbol().c_str(), b.locate(), total_messages(s), s.added_orders,
                         s.unknown_ref, s.over_reduction, s.duplicate_add_ref, s.locked[kRegular],
                         s.crossed[kRegular], b.book().order_count(),
                         bid ? std::to_string(*bid).c_str() : "",
                         ask ? std::to_string(*ask).c_str() : "");
        });
        std::printf("\nPer-symbol summary written to %s\n", summary_path.c_str());
    }

    const bool clean = rep.decode_errors == 0 && books_with_problems == 0 &&
                       rep.invariant_failures == 0 && rep.source_error.empty() &&
                       books_crossed_regular == 0 && multi.pending().overflow() == 0;
    return clean ? 0 : 2;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        usage(argv[0]);
        return 1;
    }
    const std::string path = argv[1];
    std::optional<std::string> ticker_arg;
    bool all_symbols = false;
    bool stop_at_open = false;
    std::string csv_path, summary_path;
    std::size_t levels = 5, top = 20;
    ReplayOptions opt;
    for (int i = 2; i < argc; ++i) {
        const bool has_value = i + 1 < argc;
        if (std::strcmp(argv[i], "--ticker") == 0 && has_value) {
            ticker_arg = argv[++i];
        } else if (std::strcmp(argv[i], "--all-symbols") == 0) {
            all_symbols = true;
        } else if (std::strcmp(argv[i], "--stop-at-open") == 0) {
            stop_at_open = true;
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
        } else if (std::strcmp(argv[i], "--summary-csv") == 0 && has_value) {
            summary_path = argv[++i];
        } else if (std::strcmp(argv[i], "--top") == 0 && has_value) {
            top = std::strtoull(argv[++i], nullptr, 10);
        } else {
            usage(argv[0]);
            return 1;
        }
    }
    if (all_symbols == ticker_arg.has_value()) {
        std::fprintf(stderr, "error: give exactly one of --ticker SYMBOL or --all-symbols\n");
        usage(argv[0]);
        return 1;
    }
    std::optional<std::string> ticker;
    if (ticker_arg) {
        ticker = normalize_ticker(*ticker_arg);
        if (!ticker) {
            std::fprintf(stderr,
                         "error: \"%s\" is not a valid ITCH symbol (1 to 8 printable ASCII "
                         "characters)\n",
                         ticker_arg->c_str());
            return 1;
        }
    }

    GzipFileSource source(path);
    if (!source.is_open()) {
        std::fprintf(stderr, "error: %s\n", source.error().c_str());
        return 1;
    }
    return all_symbols ? run_all(path, source, opt, summary_path, top)
                       : run_single(path, source, *ticker, opt, csv_path, levels, stop_at_open);
}
