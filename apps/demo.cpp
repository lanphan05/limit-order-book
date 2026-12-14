// Tiny walkthrough of the book. Run: ./build/ob_demo
#include <iostream>

#include "orderbook/order_book.hpp"

namespace {

void print_top(const ob::OrderBook& book) {
    auto show = [](const std::optional<ob::Price>& p) {
        return p ? std::to_string(*p) : std::string("-");
    };
    std::cout << "  best bid " << show(book.best_bid()) << " | best ask " << show(book.best_ask())
              << " | resting orders " << book.order_count() << "\n";
}

void print_trades(const std::vector<ob::Trade>& trades) {
    for (const auto& t : trades) {
        std::cout << "  TRADE maker=" << t.maker_id << " taker=" << t.taker_id << " " << t.quantity
                  << " @ " << t.price << "\n";
    }
}

}  // namespace

int main() {
    using ob::Side;
    ob::OrderBook book;

    std::cout << "Resting liquidity:\n";
    book.add_limit(1, Side::Sell, 10'100, 50);
    book.add_limit(2, Side::Sell, 10'100, 30);
    book.add_limit(3, Side::Sell, 10'200, 100);
    book.add_limit(4, Side::Buy, 9'900, 40);
    print_top(book);

    std::cout << "Aggressive buy 100 @ 10200 (sweeps two levels):\n";
    print_trades(book.add_limit(5, Side::Buy, 10'200, 100));
    print_top(book);

    std::cout << "Cancel order 4:\n";
    book.cancel(4);
    print_top(book);

    std::cout << "Market sell 10 (no bids, nothing fills):\n";
    print_trades(book.add_market(6, Side::Sell, 10));
    print_top(book);
}
