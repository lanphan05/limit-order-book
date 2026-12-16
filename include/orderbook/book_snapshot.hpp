#pragma once

// Order book snapshots for historical replay: what one stock's book looked like at a moment of
// the trading day, and how it is exported (CSV) and dated.
//
// Time: every time here is an ITCH timestamp, nanoseconds since midnight in the exchange's local
// time (US Eastern for Nasdaq), decoded from the feed. The machine's clock is never used.
// ITCH messages carry no date; the trading date comes from the file name (Nasdaq names its files
// MMDDYYYY.NASDAQ_ITCH50) or is given explicitly.
//
// Boundary: a snapshot for time T is the book AFTER every message stamped <= T has been applied
// and before any message stamped > T (see ReplayOptions::snapshot_times_ns). A message stamped
// exactly 09:30:00.000000000 is therefore included in the 09:30 snapshot.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "orderbook/order_book.hpp"

namespace ob::itch {

struct BookSnapshot {
    // Context.
    std::string trading_date;  // YYYY-MM-DD, empty if unknown
    std::string symbol;
    std::uint16_t stock_locate = 0;
    bool timed = false;                // a requested time (else a periodic, every-N snapshot)
    std::uint64_t time_ns = 0;         // the snapshot's time: the requested T, or for a periodic
                                       // snapshot the timestamp of the message just applied
    std::uint64_t last_update_ns = 0;  // timestamp of the stock's last message at or before it

    // Book state.
    std::optional<Price> best_bid, best_ask;
    std::size_t orders = 0;  // live orders, both sides
    OrderBook::SideSummary bid_total, ask_total;
    std::vector<OrderBook::LevelSummary> bids, asks;  // top N levels, best first

    // best_ask - best_bid, if both sides have orders (negative if the book is crossed).
    std::optional<Price> spread() const {
        if (!best_bid || !best_ask) return std::nullopt;
        return *best_ask - *best_bid;
    }
};

// Fills the book-state fields from `book` (top `levels` per side); the context fields are left
// for the caller. O(orders in the book) for the side totals.
BookSnapshot capture_snapshot(const OrderBook& book, std::size_t levels);

// Book ticks (1 tick = $0.0001) as dollars with 4 decimals, e.g. 2895300 -> "289.5300". Exact
// integer formatting; negative values keep their sign ("-0.0100").
std::string format_price(Price ticks);

// One CSV row per snapshot. The header has `levels` groups of bid and ask columns; a level the
// book does not have is left empty. Prices in dollars (format_price), times as HH:MM:SS.nnnnnnnnn
// plus the raw nanoseconds.
std::string snapshot_csv_header(std::size_t levels);
std::string snapshot_csv_row(const BookSnapshot& s, std::size_t levels);

// The trading date from a Nasdaq ITCH file name: "path/12302019.NASDAQ_ITCH50.gz" ->
// "2019-12-30". nullopt if the base name does not start with a valid MMDDYYYY date.
std::optional<std::string> trading_date_from_path(std::string_view path);

// Validates a YYYY-MM-DD date (e.g. from --date). Returns it unchanged, or nullopt.
std::optional<std::string> parse_trading_date(std::string_view text);

}  // namespace ob::itch
