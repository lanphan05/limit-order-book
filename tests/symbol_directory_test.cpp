// Tests for SymbolDirectory: ticker <-> stock locate for one trading day.

#include "orderbook/symbol_directory.hpp"

#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "itch_fixtures.hpp"
#include "orderbook/itch.hpp"
#include "orderbook/itch_replay.hpp"
#include "orderbook/itch_stream.hpp"

using namespace ob::itch;
using namespace itch_fixtures;
using R = SymbolDirectory::RegisterResult;

TEST(SymbolDirectory, RegisterThenLookUpBothWays) {
    SymbolDirectory dir;
    EXPECT_TRUE(dir.empty());
    EXPECT_EQ(dir.register_symbol("AAPL", 13), R::Added);
    EXPECT_EQ(dir.register_symbol("NVDA", 5708), R::Added);
    EXPECT_EQ(dir.size(), 2u);
    EXPECT_EQ(dir.locate("AAPL"), 13u);
    EXPECT_EQ(dir.locate("NVDA"), 5708u);
    EXPECT_EQ(dir.symbol(13), "AAPL");
    EXPECT_EQ(dir.symbol(5708), "NVDA");
    EXPECT_TRUE(dir.contains("AAPL"));
}

TEST(SymbolDirectory, MissingEntriesAreNulloptOrFalse) {
    SymbolDirectory dir;
    dir.register_symbol("AAPL", 13);
    EXPECT_FALSE(dir.locate("MSFT").has_value());
    EXPECT_FALSE(dir.symbol(14).has_value());
    EXPECT_FALSE(dir.contains("MSFT"));
    EXPECT_FALSE(dir.locate("").has_value());
    EXPECT_FALSE(dir.contains("aapl"));  // lookups are exact; normalize_ticker upper-cases input
}

TEST(SymbolDirectory, PaddingIsIgnoredOnRegisterAndLookup) {
    SymbolDirectory dir;
    EXPECT_EQ(dir.register_symbol("MSFT    ", 5291), R::Added);  // raw 8-byte field
    EXPECT_EQ(dir.locate("MSFT"), 5291u);
    EXPECT_EQ(dir.locate("MSFT    "), 5291u);
    EXPECT_TRUE(dir.contains("MSFT  "));
    EXPECT_EQ(dir.symbol(5291), "MSFT");  // stored without padding
}

TEST(SymbolDirectory, SameRegistrationTwiceIsHarmless) {
    SymbolDirectory dir;
    EXPECT_EQ(dir.register_symbol("AAPL", 13), R::Added);
    EXPECT_EQ(dir.register_symbol("AAPL", 13), R::AlreadyRegistered);
    EXPECT_EQ(dir.size(), 1u);
}

TEST(SymbolDirectory, ConflictsAreRejectedAndTheFirstMappingIsKept) {
    SymbolDirectory dir;
    ASSERT_EQ(dir.register_symbol("AAPL", 13), R::Added);
    ASSERT_EQ(dir.register_symbol("MSFT", 5291), R::Added);

    // Symbol already mapped to another locate.
    EXPECT_EQ(dir.register_symbol("AAPL", 99), R::SymbolConflict);
    // Locate already used by another symbol.
    EXPECT_EQ(dir.register_symbol("NVDA", 13), R::LocateConflict);
    // Both at once: reported as the symbol conflict, nothing changes.
    EXPECT_EQ(dir.register_symbol("AAPL", 5291), R::SymbolConflict);

    EXPECT_EQ(dir.size(), 2u);
    EXPECT_EQ(dir.locate("AAPL"), 13u);
    EXPECT_EQ(dir.symbol(13), "AAPL");
    EXPECT_FALSE(dir.symbol(99).has_value());
    EXPECT_FALSE(dir.contains("NVDA"));  // a rejected registration leaves no half entry
}

TEST(SymbolDirectory, InvalidInputIsRejected) {
    SymbolDirectory dir;
    EXPECT_EQ(dir.register_symbol("", 1), R::InvalidSymbol);
    EXPECT_EQ(dir.register_symbol("        ", 1), R::InvalidSymbol);
    EXPECT_EQ(dir.register_symbol("TOOLONGSY", 1), R::InvalidSymbol);
    EXPECT_EQ(dir.register_symbol("AB CD", 1), R::InvalidSymbol);
    EXPECT_EQ(dir.register_symbol(" AAPL", 1), R::InvalidSymbol);
    EXPECT_EQ(dir.register_symbol("AAPL", 0), R::InvalidLocate);  // 0 = market-wide
    EXPECT_TRUE(dir.empty());
    EXPECT_STREQ(register_result_name(R::LocateConflict), "locate already has another symbol");
}

TEST(SymbolDirectory, AddReadsTheDecodedStockDirectoryMessage) {
    SymbolDirectory dir;
    const Msg m = stock_directory(5708, "NVDA");
    Message decoded;
    ASSERT_EQ(decode(Bytes(m.bytes.data(), m.bytes.size()), decoded).status, DecodeStatus::Ok);
    EXPECT_EQ(dir.add(std::get<StockDirectory>(decoded)), R::Added);
    EXPECT_EQ(dir.locate("NVDA"), 5708u);
}

TEST(SymbolDirectory, ClearForgetsEverythingForANewTradingDay) {
    SymbolDirectory dir;
    dir.register_symbol("AAPL", 13);
    dir.register_symbol("MSFT", 5291);
    dir.clear();
    EXPECT_TRUE(dir.empty());
    EXPECT_FALSE(dir.locate("AAPL").has_value());
    EXPECT_FALSE(dir.symbol(13).has_value());
    // The next day may assign the same code to a different stock: no conflict after clear().
    EXPECT_EQ(dir.register_symbol("AAL", 13), R::Added);
}

TEST(SymbolDirectory, ReplayResetsTheDirectoryForEachDay) {
    // Day 1: AAPL is locate 13. Day 2: locate 13 is another stock and AAPL is 14.
    const auto day1 =
        frames({stock_directory(13, "AAPL", 1), add_order(13, 1, 'B', 100, "AAPL", 1'000'000, 2)});
    const auto day2 = frames({stock_directory(13, "AAL", 1), stock_directory(14, "AAPL", 1),
                              add_order(14, 7, 'S', 50, "AAPL", 1'000'100, 2),
                              add_order(13, 8, 'B', 10, "AAL", 500'000, 2)});
    SingleStockFilter r("AAPL");
    MemorySource s1(Bytes(day1.data(), day1.size()));
    replay(s1, r, ReplayOptions{});
    EXPECT_EQ(r.locate(), 13u);
    EXPECT_TRUE(r.book().contains(1));

    MemorySource s2(Bytes(day2.data(), day2.size()));
    replay(s2, r, ReplayOptions{});
    EXPECT_EQ(r.locate(), 14u);          // re-resolved from day 2's directory
    EXPECT_FALSE(r.book().contains(1));  // day 1's book is gone
    EXPECT_TRUE(r.book().contains(7));   // AAPL's day 2 order
    EXPECT_FALSE(r.book().contains(8));  // locate 13 is AAL today, not AAPL
    EXPECT_EQ(r.directory().symbol(13), "AAL");

    AllStocksFilter m;
    MemorySource m1(Bytes(day1.data(), day1.size()));
    replay(m1, m, ReplayOptions{});
    MemorySource m2(Bytes(day2.data(), day2.size()));
    replay(m2, m, ReplayOptions{});
    EXPECT_EQ(m.symbol_count(), 2u);
    EXPECT_EQ(m.find("AAL")->locate(), 13u);
    EXPECT_FALSE(m.find("AAL")->book().contains(1));  // no day 1 order leaked into AAL's book
    EXPECT_EQ(m.find("AAPL")->book().order_count(), 1u);
}

TEST(SymbolDirectory, ConflictingDirectoryEntryNeverCreatesABook) {
    AllStocksFilter m;
    const auto data =
        frames({stock_directory(13, "AAPL", 1), stock_directory(13, "NVDA", 1),
                stock_directory(20, "AAPL", 1), add_order(13, 1, 'B', 100, "AAPL", 1'000'000, 2),
                add_order(20, 2, 'B', 100, "AAPL", 1'000'000, 2)});
    MemorySource src(Bytes(data.data(), data.size()));
    replay(src, m, ReplayOptions{});
    EXPECT_EQ(m.symbol_count(), 1u);
    EXPECT_EQ(m.duplicate_locate_entries(), 2u);  // one locate conflict + one symbol conflict
    EXPECT_EQ(m.find("NVDA"), nullptr);
    EXPECT_EQ(m.find("AAPL")->book().order_count(), 1u);
    EXPECT_EQ(m.unregistered_locate_messages(), 1u);  // the add on locate 20
}
