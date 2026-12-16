#pragma once

// Hand-built ITCH 5.0 binary fixtures shared by the decoder and replay tests. Each builder
// mirrors one message table of the Nasdaq TotalView-ITCH 5.0 spec, field by field.

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace itch_fixtures {

// ---------------------------------------------------------------------------------------------
// Fixture builder: appends big-endian fields, mirroring the spec tables.
// ---------------------------------------------------------------------------------------------
class Msg {
  public:
    Msg& u8(std::uint64_t v) { return put(v, 1); }
    Msg& u16(std::uint64_t v) { return put(v, 2); }
    Msg& u32(std::uint64_t v) { return put(v, 4); }
    Msg& u48(std::uint64_t v) { return put(v, 6); }
    Msg& u64(std::uint64_t v) { return put(v, 8); }
    Msg& ch(char c) { return u8(static_cast<unsigned char>(c)); }
    // Alpha field: left justified, right padded with spaces to `width`.
    Msg& alpha(std::string_view s, std::size_t width) {
        for (std::size_t i = 0; i < width; ++i) {
            bytes.push_back(i < s.size() ? static_cast<std::uint8_t>(s[i]) : ' ');
        }
        return *this;
    }
    // Message type, stock locate, tracking number, timestamp (offsets 0..10).
    Msg& header(char type, std::uint16_t locate, std::uint64_t ts, std::uint16_t tracking = 7) {
        return ch(type).u16(locate).u16(tracking).u48(ts);
    }

    std::vector<std::uint8_t> bytes;

  private:
    Msg& put(std::uint64_t v, int width) {
        for (int i = width - 1; i >= 0; --i) {
            bytes.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
        }
        return *this;
    }
};

inline Msg system_event(char code, std::uint64_t ts = 1) {
    return Msg().header('S', 0, ts).ch(code);
}

inline Msg stock_directory(std::uint16_t locate, std::string_view symbol, std::uint64_t ts = 2) {
    return Msg()
        .header('R', locate, ts)
        .alpha(symbol, 8)
        .ch('Q')        // market category
        .ch('N')        // financial status
        .u32(100)       // round lot size
        .ch('N')        // round lots only
        .ch('C')        // issue classification
        .alpha("Z", 2)  // issue subtype
        .ch('P')        // authenticity
        .ch('N')        // short sale threshold
        .ch(' ')        // IPO flag
        .ch('1')        // LULD reference price tier
        .ch('N')        // ETP flag
        .u32(0)         // ETP leverage factor
        .ch('N');       // inverse indicator
}

inline Msg add_order(std::uint16_t locate, std::uint64_t ref, char side, std::uint32_t shares,
                     std::string_view symbol, std::uint32_t price, std::uint64_t ts = 3) {
    return Msg().header('A', locate, ts).u64(ref).ch(side).u32(shares).alpha(symbol, 8).u32(price);
}

// 'F': Add Order with MPID attribution (40 bytes).
inline Msg add_order_mpid(std::uint16_t locate, std::uint64_t ref, char side, std::uint32_t shares,
                          std::string_view symbol, std::uint32_t price, std::string_view mpid,
                          std::uint64_t ts = 3) {
    return Msg()
        .header('F', locate, ts)
        .u64(ref)
        .ch(side)
        .u32(shares)
        .alpha(symbol, 8)
        .u32(price)
        .alpha(mpid, 4);
}

inline Msg executed(std::uint16_t locate, std::uint64_t ref, std::uint32_t shares,
                    std::uint64_t ts = 4) {
    return Msg().header('E', locate, ts).u64(ref).u32(shares).u64(9001);
}

inline Msg executed_with_price(std::uint16_t locate, std::uint64_t ref, std::uint32_t shares,
                               char printable, std::uint32_t price, std::uint64_t ts = 5) {
    return Msg().header('C', locate, ts).u64(ref).u32(shares).u64(9002).ch(printable).u32(price);
}

inline Msg cancel(std::uint16_t locate, std::uint64_t ref, std::uint32_t shares,
                  std::uint64_t ts = 6) {
    return Msg().header('X', locate, ts).u64(ref).u32(shares);
}

inline Msg del(std::uint16_t locate, std::uint64_t ref, std::uint64_t ts = 7) {
    return Msg().header('D', locate, ts).u64(ref);
}

inline Msg replace(std::uint16_t locate, std::uint64_t old_ref, std::uint64_t new_ref,
                   std::uint32_t shares, std::uint32_t price, std::uint64_t ts = 8) {
    return Msg().header('U', locate, ts).u64(old_ref).u64(new_ref).u32(shares).u32(price);
}

// Wraps messages in BinaryFILE framing: 2-byte big-endian payload length, then the payload.
inline std::vector<std::uint8_t> frames(const std::vector<Msg>& msgs, bool end_of_session = true) {
    std::vector<std::uint8_t> out;
    for (const Msg& m : msgs) {
        out.push_back(static_cast<std::uint8_t>(m.bytes.size() >> 8));
        out.push_back(static_cast<std::uint8_t>(m.bytes.size()));
        out.insert(out.end(), m.bytes.begin(), m.bytes.end());
    }
    if (end_of_session) {
        out.push_back(0);
        out.push_back(0);
    }
    return out;
}

}  // namespace itch_fixtures
