// Tests for the ITCH 5.0 decoder, the BinaryFILE frame reader and the counting scan.
// Every input is a small binary fixture built in this file; the real Nasdaq file is not needed.

#include <zlib.h>

#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "orderbook/itch.hpp"
#include "orderbook/itch_stats.hpp"
#include "orderbook/itch_stream.hpp"

using namespace ob::itch;
using ob::Side;

namespace {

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

Msg system_event(char code, std::uint64_t ts = 1) {
    return Msg().header('S', 0, ts).ch(code);
}

Msg stock_directory(std::uint16_t locate, std::string_view symbol, std::uint64_t ts = 2) {
    return Msg()
        .header('R', locate, ts)
        .alpha(symbol, 8)
        .ch('Q')       // market category
        .ch('N')       // financial status
        .u32(100)      // round lot size
        .ch('N')       // round lots only
        .ch('C')       // issue classification
        .alpha("Z", 2) // issue subtype
        .ch('P')       // authenticity
        .ch('N')       // short sale threshold
        .ch(' ')       // IPO flag
        .ch('1')       // LULD reference price tier
        .ch('N')       // ETP flag
        .u32(0)        // ETP leverage factor
        .ch('N');      // inverse indicator
}

Msg add_order(std::uint16_t locate, std::uint64_t ref, char side, std::uint32_t shares,
              std::string_view symbol, std::uint32_t price, std::uint64_t ts = 3) {
    return Msg().header('A', locate, ts).u64(ref).ch(side).u32(shares).alpha(symbol, 8).u32(price);
}

Msg executed(std::uint16_t locate, std::uint64_t ref, std::uint32_t shares, std::uint64_t ts = 4) {
    return Msg().header('E', locate, ts).u64(ref).u32(shares).u64(9001);
}

Msg executed_with_price(std::uint16_t locate, std::uint64_t ref, std::uint32_t shares,
                        char printable, std::uint32_t price, std::uint64_t ts = 5) {
    return Msg().header('C', locate, ts).u64(ref).u32(shares).u64(9002).ch(printable).u32(price);
}

Msg cancel(std::uint16_t locate, std::uint64_t ref, std::uint32_t shares, std::uint64_t ts = 6) {
    return Msg().header('X', locate, ts).u64(ref).u32(shares);
}

Msg del(std::uint16_t locate, std::uint64_t ref, std::uint64_t ts = 7) {
    return Msg().header('D', locate, ts).u64(ref);
}

Msg replace(std::uint16_t locate, std::uint64_t old_ref, std::uint64_t new_ref,
            std::uint32_t shares, std::uint32_t price, std::uint64_t ts = 8) {
    return Msg().header('U', locate, ts).u64(old_ref).u64(new_ref).u32(shares).u32(price);
}

// Wraps messages in BinaryFILE framing: 2-byte big-endian payload length, then the payload.
std::vector<std::uint8_t> frames(const std::vector<Msg>& msgs, bool end_of_session = true) {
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

DecodeResult decode_bytes(const std::vector<std::uint8_t>& b, Message& out) {
    return decode(Bytes(b.data(), b.size()), out);
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// Big-endian reader
// ---------------------------------------------------------------------------------------------
TEST(BigEndianReader, ReadsEachWidthMostSignificantByteFirst) {
    const std::vector<std::uint8_t> b = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};
    BigEndianReader r(Bytes(b.data(), b.size()));
    EXPECT_EQ(r.u8(0), 0x01u);
    EXPECT_EQ(r.u16(0), 0x0102u);
    EXPECT_EQ(r.u32(0), 0x01020304u);
    EXPECT_EQ(r.u48(2), 0x030405060708u);
    EXPECT_EQ(r.u64(0), 0x0102030405060708u);
    EXPECT_TRUE(r.ok());
}

TEST(BigEndianReader, OutOfBoundsReadFailsWithoutReading) {
    const std::vector<std::uint8_t> b = {0xAA, 0xBB, 0xCC};
    BigEndianReader r(Bytes(b.data(), b.size()));
    EXPECT_EQ(r.u16(1), 0xBBCCu);  // last two bytes: fine
    EXPECT_TRUE(r.ok());
    EXPECT_EQ(r.u32(0), 0u);       // needs 4 bytes, only 3 exist
    EXPECT_FALSE(r.ok());          // sticky
    EXPECT_EQ(r.u8(0), 0xAAu);     // later in-range reads still work, flag stays false
    EXPECT_FALSE(r.ok());
}

TEST(BigEndianReader, HugeOffsetDoesNotOverflowTheCheck) {
    const std::vector<std::uint8_t> b = {1, 2};
    BigEndianReader r(Bytes(b.data(), b.size()));
    EXPECT_EQ(r.u64(SIZE_MAX - 3), 0u);  // offset + 8 would wrap around
    EXPECT_FALSE(r.ok());
}

// ---------------------------------------------------------------------------------------------
// Spec lengths
// ---------------------------------------------------------------------------------------------
TEST(ItchSpec, MessageLengthsMatchTheSpecTables) {
    const std::vector<std::pair<char, std::size_t>> expected = {
        {'S', 12}, {'R', 39}, {'H', 25}, {'Y', 20}, {'L', 26}, {'V', 35}, {'W', 12}, {'K', 28},
        {'J', 35}, {'h', 21}, {'A', 36}, {'F', 40}, {'E', 31}, {'C', 36}, {'X', 23}, {'D', 19},
        {'U', 35}, {'P', 44}, {'Q', 40}, {'B', 19}, {'I', 50}, {'N', 20}, {'O', 48}};
    for (const auto& [type, len] : expected) {
        EXPECT_EQ(message_length(type), len) << "type " << type;
    }
    EXPECT_FALSE(message_length('Z').has_value());
    EXPECT_FALSE(message_length('a').has_value());
}

TEST(ItchSpec, BuildersProduceSpecLengths) {
    EXPECT_EQ(system_event('O').bytes.size(), 12u);
    EXPECT_EQ(stock_directory(1, "AAPL").bytes.size(), 39u);
    EXPECT_EQ(add_order(1, 1, 'B', 1, "AAPL", 1).bytes.size(), 36u);
    EXPECT_EQ(executed(1, 1, 1).bytes.size(), 31u);
    EXPECT_EQ(executed_with_price(1, 1, 1, 'Y', 1).bytes.size(), 36u);
    EXPECT_EQ(cancel(1, 1, 1).bytes.size(), 23u);
    EXPECT_EQ(del(1, 1).bytes.size(), 19u);
    EXPECT_EQ(replace(1, 1, 2, 1, 1).bytes.size(), 35u);
}

// ---------------------------------------------------------------------------------------------
// Decoding each book-relevant message
// ---------------------------------------------------------------------------------------------

// Written out byte by byte (not with the builder) so a mistake shared by the builder and the
// decoder cannot hide. Add Order: locate 13, tracking 2, time 34200.000000001 s (09:30),
// ref 0x0102030405060708, Buy 100 shares of AAPL at $291.5200.
TEST(ItchDecode, AddOrderFromRawBytes) {
    const std::vector<std::uint8_t> raw = {
        'A',                                             // 0  message type
        0x00, 0x0D,                                      // 1  stock locate = 13
        0x00, 0x02,                                      // 3  tracking number = 2
        0x1F, 0x1A, 0xCE, 0xD9, 0xF0, 0x01,              // 5  timestamp = 34200000000001 ns
        0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,  // 11 order reference
        'B',                                             // 19 buy/sell
        0x00, 0x00, 0x00, 0x64,                          // 20 shares = 100
        'A', 'A', 'P', 'L', ' ', ' ', ' ', ' ',          // 24 stock
        0x00, 0x2C, 0x7B, 0x80,                          // 32 price = 2915200 -> $291.5200
    };
    ASSERT_EQ(raw.size(), 36u);
    Message m;
    ASSERT_EQ(decode_bytes(raw, m).status, DecodeStatus::Ok);
    const auto& a = std::get<AddOrder>(m);
    EXPECT_EQ(a.header.type, 'A');
    EXPECT_EQ(a.header.stock_locate, 13u);
    EXPECT_EQ(a.header.tracking_number, 2u);
    EXPECT_EQ(a.header.timestamp_ns, 34'200'000'000'001u);
    EXPECT_EQ(a.order_ref, 0x0102030405060708u);
    EXPECT_EQ(a.side, Side::Buy);
    EXPECT_EQ(a.shares, 100u);
    EXPECT_EQ(trim_symbol(a.stock), "AAPL");
    EXPECT_EQ(a.price, 2'915'200u);
    EXPECT_FALSE(a.has_attribution);
}

TEST(ItchDecode, AddOrderWithAttribution) {
    Msg f = Msg().header('F', 5, 10).u64(77).ch('S').u32(300).alpha("MSFT", 8).u32(1'575'000);
    f.alpha("GSCO", 4);
    Message m;
    ASSERT_EQ(decode_bytes(f.bytes, m).status, DecodeStatus::Ok);
    const auto& a = std::get<AddOrder>(m);
    EXPECT_EQ(a.header.type, 'F');
    EXPECT_EQ(a.side, Side::Sell);
    EXPECT_EQ(a.shares, 300u);
    EXPECT_EQ(trim_symbol(a.stock), "MSFT");
    EXPECT_EQ(a.price, 1'575'000u);
    EXPECT_TRUE(a.has_attribution);
    EXPECT_EQ(std::string_view(a.attribution.data(), 4), "GSCO");
}

TEST(ItchDecode, OrderExecuted) {
    Message m;
    ASSERT_EQ(decode_bytes(executed(9, 555, 40).bytes, m).status, DecodeStatus::Ok);
    const auto& e = std::get<OrderExecuted>(m);
    EXPECT_EQ(e.header.stock_locate, 9u);
    EXPECT_EQ(e.order_ref, 555u);
    EXPECT_EQ(e.executed_shares, 40u);
    EXPECT_EQ(e.match_number, 9001u);
}

TEST(ItchDecode, OrderExecutedWithPriceKeepsPriceAndPrintableFlag) {
    Message m;
    ASSERT_EQ(decode_bytes(executed_with_price(9, 555, 25, 'Y', 2'915'100).bytes, m).status,
              DecodeStatus::Ok);
    auto c = std::get<OrderExecutedWithPrice>(m);
    EXPECT_EQ(c.order_ref, 555u);
    EXPECT_EQ(c.executed_shares, 25u);
    EXPECT_EQ(c.match_number, 9002u);
    EXPECT_TRUE(c.printable);
    EXPECT_EQ(c.execution_price, 2'915'100u);

    ASSERT_EQ(decode_bytes(executed_with_price(9, 555, 25, 'N', 2'915'000).bytes, m).status,
              DecodeStatus::Ok);
    c = std::get<OrderExecutedWithPrice>(m);
    EXPECT_FALSE(c.printable);
    EXPECT_EQ(c.execution_price, 2'915'000u);
}

TEST(ItchDecode, OrderCancelAndDelete) {
    Message m;
    ASSERT_EQ(decode_bytes(cancel(9, 555, 15).bytes, m).status, DecodeStatus::Ok);
    EXPECT_EQ(std::get<OrderCancel>(m).order_ref, 555u);
    EXPECT_EQ(std::get<OrderCancel>(m).cancelled_shares, 15u);

    ASSERT_EQ(decode_bytes(del(9, 556).bytes, m).status, DecodeStatus::Ok);
    EXPECT_EQ(std::get<OrderDelete>(m).order_ref, 556u);
}

TEST(ItchDecode, OrderReplaceCarriesOriginalAndNewReference) {
    Message m;
    ASSERT_EQ(decode_bytes(replace(9, 555, 0xFFFF'0000'0000'0001, 80, 2'916'000).bytes, m).status,
              DecodeStatus::Ok);
    const auto& u = std::get<OrderReplace>(m);
    EXPECT_EQ(u.original_order_ref, 555u);
    EXPECT_EQ(u.new_order_ref, 0xFFFF'0000'0000'0001u);  // full 64 bits, high bit set
    EXPECT_EQ(u.shares, 80u);
    EXPECT_EQ(u.price, 2'916'000u);
}

TEST(ItchDecode, StockDirectoryMapsSymbolToLocate) {
    Message m;
    ASSERT_EQ(decode_bytes(stock_directory(13, "AAPL").bytes, m).status, DecodeStatus::Ok);
    const auto& d = std::get<StockDirectory>(m);
    EXPECT_EQ(d.header.stock_locate, 13u);
    EXPECT_EQ(trim_symbol(d.stock), "AAPL");
    EXPECT_EQ(d.market_category, 'Q');
    EXPECT_EQ(d.round_lot_size, 100u);
    EXPECT_EQ(d.luld_reference_price_tier, '1');
    EXPECT_EQ(d.inverse_indicator, 'N');
}

TEST(ItchDecode, SymbolWithEightCharactersIsNotTrimmed) {
    Message m;
    ASSERT_EQ(decode_bytes(stock_directory(1, "ABCDEFGH").bytes, m).status, DecodeStatus::Ok);
    EXPECT_EQ(trim_symbol(std::get<StockDirectory>(m).stock), "ABCDEFGH");
}

TEST(ItchDecode, SystemEvent) {
    Message m;
    ASSERT_EQ(decode_bytes(system_event('O', 11'072'000'000'000).bytes, m).status,
              DecodeStatus::Ok);
    EXPECT_EQ(std::get<SystemEvent>(m).event_code, 'O');
    EXPECT_EQ(std::get<SystemEvent>(m).header.timestamp_ns, 11'072'000'000'000u);
}

TEST(ItchDecode, KnownNonBookTypeDecodesHeaderOnly) {
    // Trade (non-cross) 'P' is 44 bytes; header then 33 bytes of body we do not decode yet.
    Msg p = Msg().header('P', 13, 99);
    p.bytes.resize(44, 0);
    Message m;
    ASSERT_EQ(decode_bytes(p.bytes, m).status, DecodeStatus::Ok);
    EXPECT_EQ(std::get<OtherMessage>(m).header.type, 'P');
    EXPECT_EQ(std::get<OtherMessage>(m).header.stock_locate, 13u);
}

// ---------------------------------------------------------------------------------------------
// Truncated, malformed, unsupported
// ---------------------------------------------------------------------------------------------
TEST(ItchDecode, ShorterThanSpecIsTruncated) {
    auto b = add_order(1, 1, 'B', 100, "AAPL", 1).bytes;
    b.pop_back();  // 35 of 36 bytes
    Message m;
    EXPECT_EQ(decode_bytes(b, m).status, DecodeStatus::Truncated);
    EXPECT_TRUE(std::holds_alternative<std::monostate>(m));

    const std::vector<std::uint8_t> type_only = {'U'};
    EXPECT_EQ(decode_bytes(type_only, m).status, DecodeStatus::Truncated);
}

TEST(ItchDecode, LongerThanSpecIsMalformed) {
    auto b = del(1, 1).bytes;
    b.push_back(0);
    Message m;
    EXPECT_EQ(decode_bytes(b, m).status, DecodeStatus::Malformed);
}

TEST(ItchDecode, InvalidSideIsMalformed) {
    Message m;
    EXPECT_EQ(decode_bytes(add_order(1, 1, 'X', 100, "AAPL", 1).bytes, m).status,
              DecodeStatus::Malformed);
}

TEST(ItchDecode, InvalidPrintableFlagIsMalformed) {
    Message m;
    EXPECT_EQ(decode_bytes(executed_with_price(1, 1, 1, '?', 1).bytes, m).status,
              DecodeStatus::Malformed);
}

TEST(ItchDecode, UnknownTypeIsUnsupported) {
    Message m;
    const std::vector<std::uint8_t> b = {'Z', 0, 0, 0, 0};
    EXPECT_EQ(decode_bytes(b, m).status, DecodeStatus::Unsupported);
    const std::vector<std::uint8_t> empty;
    EXPECT_EQ(decode_bytes(empty, m).status, DecodeStatus::Unsupported);
}

// ---------------------------------------------------------------------------------------------
// BinaryFILE frame reader
// ---------------------------------------------------------------------------------------------
TEST(FrameReader, SplitsFramesAndSeesEndOfSession) {
    const auto data = frames({system_event('O'), del(1, 42)});
    MemorySource src(Bytes(data.data(), data.size()));
    FrameReader fr(src);
    Bytes p;
    ASSERT_EQ(fr.next(p), FrameStatus::Frame);
    EXPECT_EQ(p.size(), 12u);
    EXPECT_EQ(p[0], 'S');
    ASSERT_EQ(fr.next(p), FrameStatus::Frame);
    EXPECT_EQ(p.size(), 19u);
    EXPECT_EQ(p[0], 'D');
    EXPECT_EQ(fr.next(p), FrameStatus::EndOfSession);
    EXPECT_EQ(fr.next(p), FrameStatus::EndOfStream);
    EXPECT_EQ(fr.bytes_consumed(), data.size());
}

TEST(FrameReader, FramesSplitAcrossOneByteReads) {
    // The source hands over one byte per read, so every length prefix and payload is split.
    const auto data = frames({add_order(1, 1, 'B', 10, "AAPL", 100), replace(1, 1, 2, 5, 101)});
    MemorySource src(Bytes(data.data(), data.size()), 1);
    FrameReader fr(src);
    Bytes p;
    Message m;
    ASSERT_EQ(fr.next(p), FrameStatus::Frame);
    ASSERT_EQ(decode(p, m).status, DecodeStatus::Ok);
    EXPECT_EQ(std::get<AddOrder>(m).shares, 10u);
    ASSERT_EQ(fr.next(p), FrameStatus::Frame);
    ASSERT_EQ(decode(p, m).status, DecodeStatus::Ok);
    EXPECT_EQ(std::get<OrderReplace>(m).new_order_ref, 2u);
    EXPECT_EQ(fr.next(p), FrameStatus::EndOfSession);
    EXPECT_EQ(fr.next(p), FrameStatus::EndOfStream);
}

TEST(FrameReader, ManyFramesRefillTheBuffer) {
    // 5,000 x 21 bytes = 105 KB through a buffer of the minimum size (64 KiB + 2).
    std::vector<Msg> msgs(5000, del(1, 1));
    const auto data = frames(msgs, false);
    MemorySource src(Bytes(data.data(), data.size()), 4096);
    FrameReader fr(src, 0);
    Bytes p;
    int n = 0;
    while (fr.next(p) == FrameStatus::Frame) {
        ASSERT_EQ(p.size(), 19u);
        ++n;
    }
    EXPECT_EQ(n, 5000);
}

TEST(FrameReader, TruncatedLengthPrefix) {
    auto data = frames({del(1, 1)}, false);
    data.push_back(0x00);  // first byte of a length prefix, then the data ends
    MemorySource src(Bytes(data.data(), data.size()));
    FrameReader fr(src);
    Bytes p;
    EXPECT_EQ(fr.next(p), FrameStatus::Frame);
    EXPECT_EQ(fr.next(p), FrameStatus::TruncatedLength);
}

TEST(FrameReader, TruncatedPayload) {
    auto data = frames({del(1, 1)}, false);
    data.pop_back();  // the prefix says 19 bytes, only 18 arrive
    MemorySource src(Bytes(data.data(), data.size()));
    FrameReader fr(src);
    Bytes p;
    EXPECT_EQ(fr.next(p), FrameStatus::TruncatedPayload);
}

// ---------------------------------------------------------------------------------------------
// Counting scan
// ---------------------------------------------------------------------------------------------
TEST(Scan, CountsByTypeAndSeparatesProblems) {
    Msg short_add = add_order(1, 1, 'B', 1, "AAPL", 1);
    short_add.bytes.pop_back();
    Msg long_del = del(1, 1);
    long_del.bytes.push_back(0);
    const Msg unknown = Msg().ch('Z').u32(0);

    const auto data = frames({system_event('O'), stock_directory(1, "AAPL"), short_add, long_del,
                              unknown, add_order(1, 5, 'S', 10, "AAPL", 100),
                              executed_with_price(1, 5, 4, '?', 100)});
    MemorySource src(Bytes(data.data(), data.size()));
    const ScanReport r = scan(src, {});

    EXPECT_EQ(r.frames, 7u);
    EXPECT_EQ(r.decoded['S'], 1u);
    EXPECT_EQ(r.decoded['R'], 1u);
    EXPECT_EQ(r.decoded['A'], 1u);
    EXPECT_EQ(r.truncated['A'], 1u);
    EXPECT_EQ(r.malformed['D'], 1u);
    EXPECT_EQ(r.malformed['C'], 1u);
    EXPECT_EQ(r.unsupported['Z'], 1u);
    EXPECT_EQ(r.total(r.decoded), 3u);
    EXPECT_EQ(r.total(r.truncated), 1u);
    EXPECT_EQ(r.total(r.malformed), 2u);
    EXPECT_EQ(r.total(r.unsupported), 1u);
    EXPECT_TRUE(r.end_of_session_seen);
    EXPECT_FALSE(r.stream_truncated());
    EXPECT_EQ(r.final_status, FrameStatus::EndOfStream);
}

TEST(Scan, ReportsStreamTruncationAndDataAfterEndOfSession) {
    auto data = frames({system_event('O')});  // ends with the end-of-session marker
    const auto after = frames({del(1, 1)}, false);
    data.insert(data.end(), after.begin(), after.end());      // a whole frame after the marker
    auto cut = frames({del(1, 2)}, false);
    data.insert(data.end(), cut.begin(), cut.end() - 1);      // then one that is cut short
    MemorySource src(Bytes(data.data(), data.size()));
    const ScanReport r = scan(src, {});
    EXPECT_TRUE(r.end_of_session_seen);
    EXPECT_EQ(r.frames_after_end_of_session, 1u);
    EXPECT_TRUE(r.stream_truncated());
    EXPECT_EQ(r.final_status, FrameStatus::TruncatedPayload);
}

TEST(Scan, TickerLifecycleWithReplaceRekeysTheOrder) {
    const auto data = frames({
        system_event('O', 1),
        stock_directory(13, "AAPL", 2),
        stock_directory(14, "MSFT", 2),
        add_order(13, 100, 'B', 500, "AAPL", 2'915'200, 3),
        add_order(14, 200, 'S', 50, "MSFT", 1'575'000, 3),  // other stock: not counted for AAPL
        executed(13, 100, 100, 4),                          // 400 left
        executed_with_price(13, 100, 50, 'N', 2'915'100, 5),// 350 left, non-printable
        cancel(13, 100, 50, 6),                             // 300 left
        replace(13, 100, 101, 300, 2'915'300, 7),           // ref 100 gone, 101 live
        executed_with_price(13, 101, 120, 'Y', 2'915'300, 8),  // uses the NEW ref
        del(13, 101, 9),
        del(13, 100, 10),  // old ref after replace: must be flagged as unknown
    });
    MemorySource src(Bytes(data.data(), data.size()));
    const ScanReport r = scan(src, ScanOptions{"AAPL", 0});

    EXPECT_EQ(r.directory.size(), 2u);
    EXPECT_EQ(r.directory.locate("AAPL"), 13u);
    EXPECT_EQ(r.directory.locate("MSFT"), 14u);
    EXPECT_FALSE(r.directory.locate("GOOG").has_value());

    const TickerStats& t = r.ticker;
    ASSERT_TRUE(t.found);
    EXPECT_EQ(t.locate, 13u);
    EXPECT_EQ(t.messages['A'], 1u);
    EXPECT_EQ(t.messages['E'], 1u);
    EXPECT_EQ(t.messages['C'], 2u);
    EXPECT_EQ(t.messages['X'], 1u);
    EXPECT_EQ(t.messages['U'], 1u);
    EXPECT_EQ(t.messages['D'], 2u);
    EXPECT_EQ(t.added_shares, 500u);
    EXPECT_EQ(t.executed_shares_e, 100u);
    EXPECT_EQ(t.c_printable, 1u);
    EXPECT_EQ(t.executed_shares_c_printable, 120u);
    EXPECT_EQ(t.c_non_printable, 1u);
    EXPECT_EQ(t.executed_shares_c_non_printable, 50u);
    EXPECT_EQ(t.cancelled_shares, 50u);
    EXPECT_EQ(t.unknown_ref, 1u);  // only the final delete of the replaced ref
    EXPECT_EQ(t.over_reduction, 0u);
    EXPECT_EQ(t.live_orders_at_end, 0u);
}

TEST(Scan, LimitStopsEarly) {
    const auto data = frames({system_event('O'), del(1, 1), del(1, 2)});
    MemorySource src(Bytes(data.data(), data.size()));
    const ScanReport r = scan(src, ScanOptions{"", 2});
    EXPECT_EQ(r.frames, 2u);
    EXPECT_TRUE(r.stopped_at_limit);
}

// ---------------------------------------------------------------------------------------------
// Gzip source: write a small .gz with zlib, then stream it back.
// ---------------------------------------------------------------------------------------------
namespace {
std::string write_gzip(const std::string& name, const std::vector<std::uint8_t>& data) {
    const std::string path = testing::TempDir() + name;
    gzFile f = gzopen(path.c_str(), "wb");
    EXPECT_NE(f, nullptr);
    EXPECT_EQ(gzwrite(f, data.data(), static_cast<unsigned>(data.size())),
              static_cast<int>(data.size()));
    gzclose(f);
    return path;
}
}  // namespace

TEST(GzipFileSource, StreamsACompressedFile) {
    std::vector<Msg> msgs = {system_event('O'), stock_directory(13, "AAPL")};
    for (std::uint64_t i = 0; i < 3000; ++i) msgs.push_back(add_order(13, i, 'B', 1, "AAPL", 1));
    const auto data = frames(msgs);
    const std::string path = write_gzip("itch_ok.gz", data);

    GzipFileSource src(path);
    ASSERT_TRUE(src.is_open());
    const ScanReport r = scan(src, ScanOptions{"AAPL", 0});
    EXPECT_EQ(r.frames, 3002u);
    EXPECT_EQ(r.decoded['A'], 3000u);
    EXPECT_EQ(r.bytes_consumed, data.size());
    EXPECT_TRUE(r.end_of_session_seen);
    EXPECT_EQ(r.final_status, FrameStatus::EndOfStream);
    EXPECT_EQ(r.ticker.live_orders_at_end, 3000u);
    std::remove(path.c_str());
}

TEST(GzipFileSource, CutOffGzipIsASourceError) {
    std::vector<Msg> msgs;
    for (std::uint64_t i = 0; i < 2000; ++i) msgs.push_back(add_order(13, i, 'B', 1, "AAPL", 1));
    const std::string path = write_gzip("itch_cut.gz", frames(msgs));

    // Keep only the first half of the compressed bytes.
    std::FILE* f = std::fopen(path.c_str(), "rb");
    ASSERT_NE(f, nullptr);
    std::vector<std::uint8_t> gz(1 << 20);
    gz.resize(std::fread(gz.data(), 1, gz.size(), f));
    std::fclose(f);
    gz.resize(gz.size() / 2);
    f = std::fopen(path.c_str(), "wb");
    ASSERT_NE(f, nullptr);
    std::fwrite(gz.data(), 1, gz.size(), f);
    std::fclose(f);

    GzipFileSource src(path);
    ASSERT_TRUE(src.is_open());
    const ScanReport r = scan(src, {});
    EXPECT_EQ(r.final_status, FrameStatus::SourceError);
    EXPECT_FALSE(r.source_error.empty());
    EXPECT_FALSE(r.end_of_session_seen);
    std::remove(path.c_str());
}

TEST(GzipFileSource, MissingFileDoesNotOpen) {
    GzipFileSource src(testing::TempDir() + "does_not_exist.gz");
    EXPECT_FALSE(src.is_open());
}
