#include "orderbook/itch.hpp"

#include <type_traits>
#include <variant>

namespace ob::itch {

namespace {

// Lengths from the ITCH 5.0 spec message tables (last field offset + its length).
// 'O' (Direct Listing with Capital Raise) was added to the spec after this format was introduced;
// it is listed so a newer file is not reported as unsupported.
constexpr std::size_t length_of(char type) {
    switch (type) {
        case 'S':
            return 12;  // System Event
        case 'R':
            return 39;  // Stock Directory
        case 'H':
            return 25;  // Stock Trading Action
        case 'Y':
            return 20;  // Reg SHO Short Sale Price Test Restricted Indicator
        case 'L':
            return 26;  // Market Participant Position
        case 'V':
            return 35;  // MWCB Decline Level
        case 'W':
            return 12;  // MWCB Status
        case 'K':
            return 28;  // IPO Quoting Period Update
        case 'J':
            return 35;  // LULD Auction Collar
        case 'h':
            return 21;  // Operational Halt
        case 'A':
            return 36;  // Add Order, no MPID
        case 'F':
            return 40;  // Add Order, MPID attribution
        case 'E':
            return 31;  // Order Executed
        case 'C':
            return 36;  // Order Executed With Price
        case 'X':
            return 23;  // Order Cancel
        case 'D':
            return 19;  // Order Delete
        case 'U':
            return 35;  // Order Replace
        case 'P':
            return 44;  // Trade (non-cross)
        case 'Q':
            return 40;  // Cross Trade
        case 'B':
            return 19;  // Broken Trade
        case 'I':
            return 50;  // NOII
        case 'N':
            return 20;  // Retail Price Improvement Indicator
        case 'O':
            return 48;  // Direct Listing with Capital Raise Price Discovery
        default:
            return 0;
    }
}

Header read_header(BigEndianReader& r) {
    Header h;
    h.type = r.alpha1(0);
    h.stock_locate = r.u16(1);
    h.tracking_number = r.u16(3);
    h.timestamp_ns = r.u48(5);
    return h;
}

}  // namespace

std::string_view trim_symbol(const Symbol& s) {
    std::size_t n = s.size();
    while (n > 0 && s[n - 1] == ' ') --n;
    return {s.data(), n};
}

NormalizedSymbol normalize_symbol(const Symbol& s) {
    std::size_t n = s.size();
    while (n > 0 && s[n - 1] == ' ') --n;  // right padding
    if (n == 0) return {{}, SymbolStatus::Empty};
    if (s[0] == ' ') return {{}, SymbolStatus::LeadingSpace};
    for (std::size_t i = 0; i < n; ++i) {
        const auto c = static_cast<unsigned char>(s[i]);
        if (c == ' ') return {{}, SymbolStatus::EmbeddedSpace};
        if (c < 0x21 || c > 0x7e) return {{}, SymbolStatus::InvalidCharacter};
    }
    return {std::string_view(s.data(), n), SymbolStatus::Ok};
}

const char* symbol_status_name(SymbolStatus s) {
    switch (s) {
        case SymbolStatus::Ok:
            return "ok";
        case SymbolStatus::Empty:
            return "empty (all spaces)";
        case SymbolStatus::LeadingSpace:
            return "leading space";
        case SymbolStatus::EmbeddedSpace:
            return "embedded space";
        case SymbolStatus::InvalidCharacter:
            return "invalid character";
    }
    return "?";
}

const Header* message_header(const Message& m) {
    return std::visit(
        [](const auto& msg) -> const Header* {
            if constexpr (std::is_same_v<std::decay_t<decltype(msg)>, std::monostate>) {
                return nullptr;
            } else {
                return &msg.header;
            }
        },
        m);
}

std::optional<std::size_t> message_length(char type) {
    const std::size_t n = length_of(type);
    if (n == 0) return std::nullopt;
    return n;
}

const char* message_name(char type) {
    switch (type) {
        case 'S':
            return "System Event";
        case 'R':
            return "Stock Directory";
        case 'H':
            return "Stock Trading Action";
        case 'Y':
            return "Reg SHO Restriction";
        case 'L':
            return "Market Participant Position";
        case 'V':
            return "MWCB Decline Level";
        case 'W':
            return "MWCB Status";
        case 'K':
            return "IPO Quoting Period Update";
        case 'J':
            return "LULD Auction Collar";
        case 'h':
            return "Operational Halt";
        case 'A':
            return "Add Order (no MPID)";
        case 'F':
            return "Add Order (MPID)";
        case 'E':
            return "Order Executed";
        case 'C':
            return "Order Executed With Price";
        case 'X':
            return "Order Cancel (partial)";
        case 'D':
            return "Order Delete";
        case 'U':
            return "Order Replace";
        case 'P':
            return "Trade (non-cross)";
        case 'Q':
            return "Cross Trade";
        case 'B':
            return "Broken Trade";
        case 'I':
            return "NOII";
        case 'N':
            return "Retail Interest (RPII)";
        case 'O':
            return "Direct Listing Capital Raise";
        default:
            return "Unknown";
    }
}

DecodeResult decode(Bytes payload, Message& out) {
    out = std::monostate{};
    if (payload.empty()) return {DecodeStatus::Unsupported, "empty payload"};

    const char type = static_cast<char>(payload[0]);
    const std::size_t expected = length_of(type);
    if (expected == 0) return {DecodeStatus::Unsupported, "message type not in ITCH 5.0 spec"};
    if (payload.size() < expected) return {DecodeStatus::Truncated, "shorter than spec length"};
    if (payload.size() > expected) return {DecodeStatus::Malformed, "longer than spec length"};

    // From here the payload length equals the spec length, so every read below is in bounds.
    // The reader still checks each one; r.ok() is verified before returning.
    BigEndianReader r(payload);
    const Header h = read_header(r);
    // Each case constructs its alternative directly in `out` (no temporary, no copy). Every
    // error path below resets `out` to std::monostate.
    auto malformed = [&out](const char* why) {
        out = std::monostate{};
        return DecodeResult{DecodeStatus::Malformed, why};
    };

    switch (type) {
        case 'S': {
            auto& e = out.emplace<SystemEvent>();
            e.header = h;
            e.event_code = r.alpha1(11);
            break;
        }
        case 'R': {
            auto& d = out.emplace<StockDirectory>();
            d.header = h;
            d.stock = r.alpha<8>(11);
            d.market_category = r.alpha1(19);
            d.financial_status = r.alpha1(20);
            d.round_lot_size = r.u32(21);
            d.round_lots_only = r.alpha1(25);
            d.issue_classification = r.alpha1(26);
            d.issue_subtype = r.alpha<2>(27);
            d.authenticity = r.alpha1(29);
            d.short_sale_threshold = r.alpha1(30);
            d.ipo_flag = r.alpha1(31);
            d.luld_reference_price_tier = r.alpha1(32);
            d.etp_flag = r.alpha1(33);
            d.etp_leverage_factor = r.u32(34);
            d.inverse_indicator = r.alpha1(38);
            break;
        }
        case 'H': {
            auto& t = out.emplace<StockTradingAction>();
            t.header = h;
            t.stock = r.alpha<8>(11);
            t.trading_state = r.alpha1(19);
            t.reserved = r.alpha1(20);
            t.reason = r.alpha<4>(21);
            if (t.trading_state != 'H' && t.trading_state != 'P' && t.trading_state != 'Q' &&
                t.trading_state != 'T') {
                return malformed("Trading State is not 'H', 'P', 'Q' or 'T'");
            }
            break;
        }
        case 'A':
        case 'F': {
            auto& a = out.emplace<AddOrder>();
            a.header = h;
            a.order_ref = r.u64(11);
            const char side = r.alpha1(19);
            if (side == 'B') {
                a.side = Side::Buy;
            } else if (side == 'S') {
                a.side = Side::Sell;
            } else {
                return malformed("Buy/Sell indicator is not 'B' or 'S'");
            }
            a.shares = r.u32(20);
            a.stock = r.alpha<8>(24);
            a.price = r.u32(32);
            if (type == 'F') {
                a.has_attribution = true;
                a.attribution = r.alpha<4>(36);
            }
            break;
        }
        case 'E': {
            auto& e = out.emplace<OrderExecuted>();
            e.header = h;
            e.order_ref = r.u64(11);
            e.executed_shares = r.u32(19);
            e.match_number = r.u64(23);
            break;
        }
        case 'C': {
            auto& c = out.emplace<OrderExecutedWithPrice>();
            c.header = h;
            c.order_ref = r.u64(11);
            c.executed_shares = r.u32(19);
            c.match_number = r.u64(23);
            const char printable = r.alpha1(31);
            if (printable == 'Y') {
                c.printable = true;
            } else if (printable == 'N') {
                c.printable = false;
            } else {
                return malformed("Printable flag is not 'Y' or 'N'");
            }
            c.execution_price = r.u32(32);
            break;
        }
        case 'X': {
            auto& x = out.emplace<OrderCancel>();
            x.header = h;
            x.order_ref = r.u64(11);
            x.cancelled_shares = r.u32(19);
            break;
        }
        case 'D': {
            auto& d = out.emplace<OrderDelete>();
            d.header = h;
            d.order_ref = r.u64(11);
            break;
        }
        case 'U': {
            auto& u = out.emplace<OrderReplace>();
            u.header = h;
            u.original_order_ref = r.u64(11);
            u.new_order_ref = r.u64(19);
            u.shares = r.u32(27);
            u.price = r.u32(31);
            break;
        }
        default:
            out.emplace<OtherMessage>(OtherMessage{h});
            break;
    }

    if (!r.ok()) return malformed("field read out of bounds");
    return {};
}

}  // namespace ob::itch
