#include "orderbook/itch_stats.hpp"

#include <algorithm>
#include <numeric>
#include <type_traits>
#include <variant>

namespace ob::itch {

StockDirectoryIndex::AddResult StockDirectoryIndex::add(const StockDirectory& d) {
    const NormalizedSymbol sym = normalize_symbol(d.stock);
    if (!sym.ok()) return AddResult::InvalidSymbol;
    return by_symbol_.emplace(std::string(sym.symbol), d.header.stock_locate).second
               ? AddResult::Added
               : AddResult::Duplicate;
}

std::optional<std::uint16_t> StockDirectoryIndex::locate(std::string_view symbol) const {
    while (!symbol.empty() && symbol.back() == ' ') symbol.remove_suffix(1);
    const auto it = by_symbol_.find(std::string(symbol));
    if (it == by_symbol_.end()) return std::nullopt;
    return it->second;
}

std::vector<std::string> StockDirectoryIndex::suggest(std::string_view symbol,
                                                     std::size_t max) const {
    const std::string_view prefix = symbol.substr(0, std::min<std::size_t>(symbol.size(), 2));
    std::vector<std::string> out;
    if (prefix.empty()) return out;
    for (const auto& [known, locate] : by_symbol_) {
        if (std::string_view(known).substr(0, prefix.size()) == prefix) out.push_back(known);
    }
    std::sort(out.begin(), out.end());
    if (out.size() > max) out.resize(max);
    return out;
}

std::uint64_t ScanReport::total(const TypeCounts& c) const {
    return std::accumulate(c.begin(), c.end(), std::uint64_t{0});
}

namespace {

std::size_t type_index(char type) { return static_cast<unsigned char>(type); }

const Header& header_of(const Message& m) {
    static const Header kEmpty{};
    return std::visit(
        [](const auto& msg) -> const Header& {
            if constexpr (std::is_same_v<std::decay_t<decltype(msg)>, std::monostate>) {
                return kEmpty;
            } else {
                return msg.header;
            }
        },
        m);
}

// Tracks the live orders of one stock so execution / cancel / delete / replace messages can be
// checked against the add that created them. This is bookkeeping only (ref -> shares left),
// not an order book: no price levels, no priority.
class TickerTracker {
  public:
    explicit TickerTracker(TickerStats& s) : s_(s) {}

    void on(const Message& m) {
        if (const auto* a = std::get_if<AddOrder>(&m)) {
            s_.added_shares += a->shares;
            if (!live_.emplace(a->order_ref, a->shares).second) ++s_.duplicate_add_ref;
        } else if (const auto* e = std::get_if<OrderExecuted>(&m)) {
            s_.executed_shares_e += e->executed_shares;
            reduce(e->order_ref, e->executed_shares);
        } else if (const auto* c = std::get_if<OrderExecutedWithPrice>(&m)) {
            if (c->printable) {
                ++s_.c_printable;
                s_.executed_shares_c_printable += c->executed_shares;
            } else {
                ++s_.c_non_printable;
                s_.executed_shares_c_non_printable += c->executed_shares;
            }
            reduce(c->order_ref, c->executed_shares);
        } else if (const auto* x = std::get_if<OrderCancel>(&m)) {
            s_.cancelled_shares += x->cancelled_shares;
            reduce(x->order_ref, x->cancelled_shares);
        } else if (const auto* d = std::get_if<OrderDelete>(&m)) {
            if (live_.erase(d->order_ref) == 0) ++s_.unknown_ref;
        } else if (const auto* u = std::get_if<OrderReplace>(&m)) {
            // The original order disappears; a new order with a new ref replaces it.
            if (live_.erase(u->original_order_ref) == 0) ++s_.unknown_ref;
            if (!live_.emplace(u->new_order_ref, u->shares).second) ++s_.replace_ref_reused;
        }
    }

    void finish() {
        s_.live_orders_at_end = live_.size();
        for (const auto& [ref, shares] : live_) s_.live_shares_at_end += shares;
    }

  private:
    void reduce(std::uint64_t ref, std::uint32_t shares) {
        const auto it = live_.find(ref);
        if (it == live_.end()) {
            ++s_.unknown_ref;
            return;
        }
        if (shares > it->second) {
            ++s_.over_reduction;
            live_.erase(it);
            return;
        }
        it->second -= shares;
        if (it->second == 0) live_.erase(it);  // fully executed / cancelled: the order is dead
    }

    TickerStats& s_;
    std::unordered_map<std::uint64_t, std::uint32_t> live_;
};

}  // namespace

ScanReport scan(ByteSource& source, const ScanOptions& options) {
    ScanReport r;
    r.ticker.symbol = options.ticker;
    TickerTracker tracker(r.ticker);
    bool have_timestamp = false;

    FrameReader reader(source);
    Message msg;
    Bytes payload;

    while (true) {
        if (options.max_frames != 0 && r.frames >= options.max_frames) {
            r.stopped_at_limit = true;
            break;
        }
        const FrameStatus fs = reader.next(payload);
        if (fs == FrameStatus::EndOfSession) {
            r.end_of_session_seen = true;
            continue;  // keep reading: anything after the marker is reported, not ignored
        }
        if (fs != FrameStatus::Frame) {
            r.final_status = fs;
            if (fs == FrameStatus::SourceError) r.source_error = source.error();
            break;
        }

        ++r.frames;
        if (r.end_of_session_seen) ++r.frames_after_end_of_session;

        const DecodeResult res = decode(payload, msg);
        const std::size_t t = type_index(static_cast<char>(payload[0]));
        switch (res.status) {
            case DecodeStatus::Truncated: ++r.truncated[t]; continue;
            case DecodeStatus::Malformed: ++r.malformed[t]; continue;
            case DecodeStatus::Unsupported: ++r.unsupported[t]; continue;
            case DecodeStatus::Ok: ++r.decoded[t]; break;
        }

        const Header& h = header_of(msg);
        if (!have_timestamp) {
            r.first_timestamp_ns = h.timestamp_ns;
            have_timestamp = true;
        } else if (h.timestamp_ns < r.last_timestamp_ns) {
            ++r.timestamp_regressions;
        }
        r.last_timestamp_ns = h.timestamp_ns;

        if (const auto* d = std::get_if<StockDirectory>(&msg)) {
            switch (r.directory.add(*d)) {
                case StockDirectoryIndex::AddResult::Added: break;
                case StockDirectoryIndex::AddResult::Duplicate:
                    ++r.duplicate_directory_symbols;
                    break;
                case StockDirectoryIndex::AddResult::InvalidSymbol:
                    ++r.invalid_directory_symbols;
                    break;
            }
            if (!r.ticker.found && !options.ticker.empty() &&
                normalize_symbol(d->stock).symbol == options.ticker) {
                r.ticker.found = true;
                r.ticker.locate = d->header.stock_locate;
                r.ticker.directory = *d;
            }
        }

        // Stock locate 0 is used by market-wide messages (System Event, MWCB), never by a stock.
        if (r.ticker.found && h.stock_locate == r.ticker.locate) {
            ++r.ticker.messages[t];
            tracker.on(msg);
        }
    }

    tracker.finish();
    r.bytes_consumed = reader.bytes_consumed();
    return r;
}

}  // namespace ob::itch
