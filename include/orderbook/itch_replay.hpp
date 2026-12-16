#pragma once

// The replay pipeline, end to end:
//
//   NASDAQ ITCH file -> Streaming Reader -> ITCH Parser -> Symbol Directory / Stock Filter
//                    -> Replay Engine -> OrderBook
//
//   Streaming Reader  itch_stream.hpp      GzipFileSource / MemorySource + FrameReader
//   ITCH Parser       itch.hpp             decode(): bytes -> Message structs
//   Symbol Directory  symbol_directory.hpp ticker <-> stock locate for the day
//   Stock Filter      stock_filter.hpp     SingleStockFilter / AllStocksFilter, FeedState
//   Replay Engine     replay_engine.hpp    ITCH message -> OrderBook call (the Adapter)
//   OrderBook         order_book.hpp       bids and asks; protocol-neutral, no ITCH
//
// replay() below is the driver that connects the first four stages; each stage is usable and
// tested on its own.

#include <cstdint>
#include <functional>
#include <string>

#include "orderbook/itch.hpp"
#include "orderbook/itch_stream.hpp"
#include "orderbook/replay_engine.hpp"
#include "orderbook/stock_filter.hpp"
#include "orderbook/symbol_directory.hpp"

namespace ob::itch {

struct ReplayOptions {
    std::uint64_t max_frames = 0;   // stop after this many frames; 0 = read everything
    std::uint64_t check_every = 0;  // run OrderBook::check_invariants every N applied messages
                                    // (and once at the end); 0 = only at the end
    // Called after every `snapshot_every` applied messages (0 = never).
    std::uint64_t snapshot_every = 0;
    std::function<void()> on_snapshot;
    // Checked after every frame; replay stops early (stopped_early) when it returns true.
    std::function<bool()> stop_if;
};

struct ReplayReport {
    std::uint64_t frames = 0;
    std::uint64_t decode_errors = 0;  // truncated + malformed + unsupported frames (skipped)
    FrameStatus final_status = FrameStatus::EndOfStream;
    std::string source_error;
    bool stopped_at_limit = false;
    bool stopped_early = false;  // ReplayOptions::stop_if returned true

    std::uint64_t applied_messages = 0;
    std::uint64_t invariant_checks = 0;
    std::uint64_t invariant_failures = 0;
    std::string first_invariant_error;
};

// Reads `source` in order and feeds every decoded message to `sink`.
ReplayReport replay(ByteSource& source, StockFilter& sink, const ReplayOptions& options);

}  // namespace ob::itch
