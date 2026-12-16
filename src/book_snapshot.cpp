#include "orderbook/book_snapshot.hpp"

#include <cinttypes>
#include <cstdio>

#include "orderbook/itch_replay.hpp"

namespace ob::itch {

namespace {

bool is_digit(char c) {
    return c >= '0' && c <= '9';
}

unsigned number(std::string_view digits) {
    unsigned v = 0;
    for (const char c : digits) v = v * 10 + static_cast<unsigned>(c - '0');
    return v;
}

bool valid_date(unsigned y, unsigned m, unsigned d) {
    static constexpr unsigned kDays[] = {31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (y < 1970 || m < 1 || m > 12 || d < 1 || d > kDays[m - 1]) return false;
    const bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    return !(m == 2 && d == 29 && !leap);
}

std::string iso_date(unsigned y, unsigned m, unsigned d) {
    char buf[16];
    std::snprintf(buf, sizeof buf, "%04u-%02u-%02u", y, m, d);
    return buf;
}

}  // namespace

BookSnapshot capture_snapshot(const OrderBook& book, std::size_t levels) {
    BookSnapshot s;
    s.best_bid = book.best_bid();
    s.best_ask = book.best_ask();
    s.orders = book.order_count();
    s.bid_total = book.side_summary(Side::Buy);
    s.ask_total = book.side_summary(Side::Sell);
    book.depth(Side::Buy, levels, s.bids);
    book.depth(Side::Sell, levels, s.asks);
    return s;
}

std::string format_price(Price ticks) {
    const bool negative = ticks < 0;
    // Unsigned magnitude: well defined even for the most negative value.
    const std::uint64_t mag =
        negative ? ~static_cast<std::uint64_t>(ticks) + 1 : static_cast<std::uint64_t>(ticks);
    char buf[32];
    std::snprintf(buf, sizeof buf, "%s%" PRIu64 ".%04" PRIu64, negative ? "-" : "", mag / 10'000,
                  mag % 10'000);
    return buf;
}

std::string snapshot_csv_header(std::size_t levels) {
    std::string h =
        "trading_date,snapshot_time,snapshot_time_ns,kind,symbol,stock_locate,last_update_time,"
        "last_update_ns,best_bid,best_ask,spread,orders,bid_orders,ask_orders,bid_levels,"
        "ask_levels,total_bid_shares,total_ask_shares";
    for (const std::string_view side : {"bid", "ask"}) {
        for (std::size_t i = 1; i <= levels; ++i) {
            for (const std::string_view field : {"_price_", "_shares_", "_orders_"}) {
                h += ',';
                h += side;
                h += field;
                h += std::to_string(i);
            }
        }
    }
    h += '\n';
    return h;
}

std::string snapshot_csv_row(const BookSnapshot& s, std::size_t levels) {
    // Appended field by field into one string: no temporaries per field.
    std::string row;
    row.reserve(256 + levels * 64);
    bool first = true;
    auto field = [&](std::string_view v) {
        if (!first) row += ',';
        first = false;
        row += v;
    };
    auto number = [&](std::uint64_t v) { field(std::to_string(v)); };
    auto price = [&](const std::optional<Price>& p) { field(p ? format_price(*p) : ""); };

    field(s.trading_date);
    field(format_time_of_day(s.time_ns));
    number(s.time_ns);
    field(s.timed ? "time" : "every");
    field(s.symbol);
    number(s.stock_locate);
    field(s.last_update_ns != 0 ? format_time_of_day(s.last_update_ns) : "");
    number(s.last_update_ns);
    price(s.best_bid);
    price(s.best_ask);
    price(s.spread());
    number(s.orders);
    number(s.bid_total.orders);
    number(s.ask_total.orders);
    number(s.bid_total.levels);
    number(s.ask_total.levels);
    number(s.bid_total.quantity);
    number(s.ask_total.quantity);
    for (const auto* side : {&s.bids, &s.asks}) {
        for (std::size_t i = 0; i < levels; ++i) {
            if (i < side->size()) {
                const auto& l = (*side)[i];
                price(l.price);
                number(l.quantity);
                number(l.orders);
            } else {
                field("");
                field("");
                field("");
            }
        }
    }
    row += '\n';
    return row;
}

std::optional<std::string> trading_date_from_path(std::string_view path) {
    const std::size_t slash = path.find_last_of("/\\");
    const std::string_view base = slash == std::string_view::npos ? path : path.substr(slash + 1);
    if (base.size() < 8) return std::nullopt;
    for (std::size_t i = 0; i < 8; ++i) {
        if (!is_digit(base[i])) return std::nullopt;
    }
    if (base.size() > 8 && is_digit(base[8])) return std::nullopt;  // a longer number
    const unsigned m = number(base.substr(0, 2)), d = number(base.substr(2, 2)),
                   y = number(base.substr(4, 4));
    if (!valid_date(y, m, d)) return std::nullopt;
    return iso_date(y, m, d);
}

std::optional<std::string> parse_trading_date(std::string_view t) {
    if (t.size() != 10 || t[4] != '-' || t[7] != '-') return std::nullopt;
    for (const std::size_t i : {0u, 1u, 2u, 3u, 5u, 6u, 8u, 9u}) {
        if (!is_digit(t[i])) return std::nullopt;
    }
    const unsigned y = number(t.substr(0, 4)), m = number(t.substr(5, 2)),
                   d = number(t.substr(8, 2));
    if (!valid_date(y, m, d)) return std::nullopt;
    return std::string(t);
}

}  // namespace ob::itch
