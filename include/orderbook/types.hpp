#pragma once

#include <cstdint>

namespace ob {

// Prices are integer ticks (e.g. 1 tick = $0.0001 for ITCH). Never use double for prices:
// floating-point rounding breaks equality and map lookups.
using Price = std::int64_t;
using Quantity = std::uint32_t;
using OrderId = std::uint64_t;

enum class Side : std::uint8_t { Buy, Sell };

struct Order {
    OrderId id;
    Side side;
    Price price;
    Quantity quantity;  // remaining (open) quantity
};

// One fill between a resting (maker) order and an incoming (taker) order.
struct Trade {
    OrderId maker_id;
    OrderId taker_id;
    Price price;  // always the resting order's price
    Quantity quantity;
};

}  // namespace ob
