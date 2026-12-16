#pragma once

// Decoder for Nasdaq TotalView-ITCH 5.0 messages.
//
// Source: Nasdaq "TotalView-ITCH 5.0" specification (nasdaqtrader.com, NQTVITCHspecification.pdf).
// Every offset and length in this file comes from the message tables in that document.
//
// Decoding works on ONE message payload at a time (the bytes after the 2-byte BinaryFILE length
// prefix, see itch_stream.hpp). It never allocates and never reads outside the payload.
//
// Data types (spec, "Data Types"):
//   - integers are unsigned, big-endian ("network byte order")
//   - alpha fields are ASCII, left justified, right padded with spaces
//   - Price(4) is an unsigned 32-bit integer with 4 implied decimals (1234500 = $123.45)
//   - timestamps are 6-byte integers: nanoseconds since midnight

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <variant>

#include "orderbook/types.hpp"

namespace ob::itch {

using Bytes = std::span<const std::uint8_t>;

// ---------------------------------------------------------------------------------------------
// Big-endian field reader with explicit bounds checks.
//
// Every read checks that [offset, offset + width) lies inside the payload. An out-of-range read
// returns 0 and sets a sticky failure flag instead of touching memory it does not own, so a
// decoder can read all fields and check ok() once at the end.
// ---------------------------------------------------------------------------------------------
class BigEndianReader {
  public:
    explicit BigEndianReader(Bytes data) : data_(data) {}

    std::uint8_t u8(std::size_t offset) { return static_cast<std::uint8_t>(read(offset, 1)); }
    std::uint16_t u16(std::size_t offset) { return static_cast<std::uint16_t>(read(offset, 2)); }
    std::uint32_t u32(std::size_t offset) { return static_cast<std::uint32_t>(read(offset, 4)); }
    std::uint64_t u48(std::size_t offset) { return read(offset, 6); }  // ITCH timestamps
    std::uint64_t u64(std::size_t offset) { return read(offset, 8); }
    char alpha1(std::size_t offset) { return static_cast<char>(u8(offset)); }

    // Copies an N-byte alpha field. On an out-of-range read the result is all spaces.
    template <std::size_t N>
    std::array<char, N> alpha(std::size_t offset) {
        std::array<char, N> out;
        out.fill(' ');
        if (!in_bounds(offset, N)) {
            ok_ = false;
            return out;
        }
        for (std::size_t i = 0; i < N; ++i) out[i] = static_cast<char>(data_[offset + i]);
        return out;
    }

    bool ok() const { return ok_; }

  private:
    // Overflow-safe check: never computes offset + width when offset alone is out of range.
    bool in_bounds(std::size_t offset, std::size_t width) const {
        return offset <= data_.size() && width <= data_.size() - offset;
    }

    std::uint64_t read(std::size_t offset, std::size_t width) {
        if (!in_bounds(offset, width)) {
            ok_ = false;
            return 0;
        }
        std::uint64_t v = 0;
        for (std::size_t i = 0; i < width; ++i) v = (v << 8) | data_[offset + i];
        return v;
    }

    Bytes data_;
    bool ok_ = true;
};

// ---------------------------------------------------------------------------------------------
// Message structs. Field names follow the spec. Prices stay as raw Price(4) integers.
// ---------------------------------------------------------------------------------------------
using Symbol = std::array<char, 8>;

// Symbol without its right padding, e.g. "AAPL    " -> "AAPL". Views into `s`. Trims only; it
// does not validate (see normalize_symbol).
std::string_view trim_symbol(const Symbol& s);

// Why normalise: the Stock field is fixed width, so "AAPL" arrives as "AAPL    " (8 bytes).
// Compared byte for byte, "AAPL    " != "AAPL", and as hash-map keys they hash differently, so a
// lookup with one form never finds an entry stored with the other. Every symbol is therefore
// stored and compared in one canonical form: padding removed.
enum class SymbolStatus : std::uint8_t {
    Ok,
    Empty,             // all 8 bytes are spaces
    LeadingSpace,      // not left-justified (the spec says alpha fields are left-justified)
    EmbeddedSpace,     // a non-space byte after the padding started, e.g. "AB  CD  "
    InvalidCharacter,  // a byte outside printable ASCII '!'..'~' (NUL, control, >= 0x7f)
};

struct NormalizedSymbol {
    std::string_view symbol;  // trimmed symbol (views the input); empty unless status == Ok
    SymbolStatus status = SymbolStatus::Empty;
    bool ok() const { return status == SymbolStatus::Ok; }
};

// Validates a fixed-width Stock field and removes its right padding: "AAPL    " -> "AAPL".
// Real symbols use upper-case letters plus a few punctuation marks ("AGM.A", "ABR-A", "ACEL+",
// "AAN=") and never an inner space, so anything else is reported, not guessed at.
NormalizedSymbol normalize_symbol(const Symbol& s);

const char* symbol_status_name(SymbolStatus s);

// Common prefix of every ITCH 5.0 message (offsets 0..10).
struct Header {
    char type = 0;                      // offset 0
    std::uint16_t stock_locate = 0;     // offset 1
    std::uint16_t tracking_number = 0;  // offset 3
    std::uint64_t timestamp_ns = 0;     // offset 5, 6 bytes, nanoseconds since midnight
};

struct SystemEvent {  // 'S', 12 bytes
    Header header;
    char event_code = 0;  // 'O' start of messages, 'S' start of system hours, 'Q' market open, ...
};

struct StockDirectory {  // 'R', 39 bytes
    Header header;       // header.stock_locate is the locate code for `stock` for this day
    Symbol stock{};
    char market_category = 0;
    char financial_status = 0;
    std::uint32_t round_lot_size = 0;
    char round_lots_only = 0;
    char issue_classification = 0;
    std::array<char, 2> issue_subtype{};
    char authenticity = 0;
    char short_sale_threshold = 0;
    char ipo_flag = 0;
    char luld_reference_price_tier = 0;
    char etp_flag = 0;
    std::uint32_t etp_leverage_factor = 0;
    char inverse_indicator = 0;
};

struct AddOrder {  // 'A' (36 bytes) or 'F' (40 bytes, adds MPID attribution)
    Header header;
    std::uint64_t order_ref = 0;
    Side side = Side::Buy;  // 'B' -> Buy, 'S' -> Sell; anything else is malformed
    std::uint32_t shares = 0;
    Symbol stock{};
    std::uint32_t price = 0;            // Price(4)
    bool has_attribution = false;       // true for 'F'
    std::array<char, 4> attribution{};  // MPID, only meaningful for 'F'
};

struct OrderExecuted {  // 'E', 31 bytes. Executes at the order's resting (display) price.
    Header header;
    std::uint64_t order_ref = 0;
    std::uint32_t executed_shares = 0;
    std::uint64_t match_number = 0;
};

struct OrderExecutedWithPrice {  // 'C', 36 bytes. Executes at a price other than the display price.
    Header header;
    std::uint64_t order_ref = 0;
    std::uint32_t executed_shares = 0;
    std::uint64_t match_number = 0;
    bool printable = false;  // 'Y'/'N'. Non-printable: shares appear later in a bulk (cross) print,
                             // so volume statistics should skip them to avoid double counting.
    std::uint32_t execution_price = 0;  // Price(4)
};

struct OrderCancel {  // 'X', 23 bytes. Partial cancel: removes cancelled_shares, order stays.
    Header header;
    std::uint64_t order_ref = 0;
    std::uint32_t cancelled_shares = 0;
};

struct OrderDelete {  // 'D', 19 bytes. Removes the whole remaining order.
    Header header;
    std::uint64_t order_ref = 0;
};

// 'U', 35 bytes. Cancel-replace: the original order is gone, and a NEW order with a NEW reference
// number takes its place (same side and stock, new shares and price, loses time priority).
// Later messages refer to new_order_ref, so a consumer must re-key its order state.
struct OrderReplace {
    Header header;
    std::uint64_t original_order_ref = 0;
    std::uint64_t new_order_ref = 0;
    std::uint32_t shares = 0;  // new total displayed quantity
    std::uint32_t price = 0;   // new display price, Price(4)
};

// 'H', 25 bytes. Trading state of one stock: halted, paused, quotation only, or trading.
// Sent for every stock at the start of the day and again whenever the state changes.
struct StockTradingAction {
    Header header;
    Symbol stock{};
    char trading_state = 0;  // 'H' halted, 'P' paused, 'Q' quotation only, 'T' trading
    char reserved = 0;
    std::array<char, 4> reason{};  // e.g. "T1  " news pending; spaces when trading
};

// A message type the spec defines but this stage does not decode field by field (trades, crosses,
// NOII, halts, ...). Its length is still checked against the spec; only the header is decoded.
struct OtherMessage {
    Header header;
};

using Message = std::variant<std::monostate, SystemEvent, StockDirectory, AddOrder, OrderExecuted,
                             OrderExecutedWithPrice, OrderCancel, OrderDelete, OrderReplace,
                             StockTradingAction, OtherMessage>;

// ---------------------------------------------------------------------------------------------
// Decoding
// ---------------------------------------------------------------------------------------------
enum class DecodeStatus : std::uint8_t {
    Ok,           // decoded (fully, or header-only for OtherMessage)
    Truncated,    // known type, but fewer bytes than the spec length
    Malformed,    // known type with too many bytes, or a field with an invalid value
    Unsupported,  // type byte not defined by the ITCH 5.0 spec (or an empty payload)
};

struct DecodeResult {
    DecodeStatus status = DecodeStatus::Ok;
    const char* reason = "";  // static string describing a non-Ok result
};

// Total length in bytes (including the type byte) of each message type in the ITCH 5.0 spec,
// or nullopt for a type the spec does not define.
std::optional<std::size_t> message_length(char type);

// Human-readable name, e.g. 'A' -> "Add Order (no MPID)". "Unknown" for undefined types.
const char* message_name(char type);

// Decodes one message payload. On a non-Ok result `out` is left as std::monostate.
DecodeResult decode(Bytes payload, Message& out);

// The common header of a decoded message, or nullptr for std::monostate.
const Header* message_header(const Message& m);

}  // namespace ob::itch
