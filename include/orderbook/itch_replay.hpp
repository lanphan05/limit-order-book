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
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "orderbook/itch.hpp"
#include "orderbook/itch_stream.hpp"
#include "orderbook/replay_engine.hpp"
#include "orderbook/stock_filter.hpp"
#include "orderbook/symbol_directory.hpp"

namespace ob::itch {

struct ReplayReport;
struct ReplayTiming;  // replay_timing.hpp

// A frame that could not be decoded (it is skipped).
struct DecodeIssue {
    std::uint64_t frame = 0;  // 1-based frame number in the file
    char type = 0;            // the frame's type byte (0 for an empty frame)
    std::size_t length = 0;   // payload length in bytes
    DecodeStatus status = DecodeStatus::Ok;
    const char* reason = "";
};

struct ReplayOptions {
    std::uint64_t max_frames = 0;   // stop after this many frames; 0 = read everything
    std::uint64_t check_every = 0;  // run OrderBook::check_invariants every N applied messages
                                    // (and once at the end); 0 = only at the end
    // Called after every `snapshot_every` applied messages (0 = never).
    std::uint64_t snapshot_every = 0;
    std::function<void()> on_snapshot;
    // Checked after every frame; replay stops early (stopped_early) when it returns true.
    std::function<bool()> stop_if;

    // Book snapshots at times of day (ns since midnight, ascending). on_snapshot_time(t) is
    // called once all messages stamped <= t have been applied, i.e. just before the first message
    // stamped after t. Times after the last message are taken at the end, but only if the whole
    // feed was read (the book cannot change after its last message).
    std::vector<std::uint64_t> snapshot_times_ns;
    std::function<void(std::uint64_t)> on_snapshot_time;

    // Called for every frame that fails to decode.
    std::function<void(const DecodeIssue&)> on_decode_error;
    // Strict mode: stop at the first decode error, replay problem (StockFilter::problem_count
    // grows) or invariant failure, instead of counting it and carrying on.
    bool stop_on_error = false;

    // Called every `progress_every` frames (0 = never) with the report so far.
    std::uint64_t progress_every = 0;
    std::function<void(const ReplayReport&)> on_progress;

    // Optional measurements (Stage 3): when set, replay() times every source read and samples
    // decode and on_message every timing->sample_every frames. Off (null) by default; what the
    // replay computes is the same either way.
    ReplayTiming* timing = nullptr;

    // Every frame's type and length are always checked. With validate_all = false (the
    // default), a frame the filter has no use for (another stock's message once the ticker is
    // resolved) skips the field decode, so a bad field value in it (a side that is not B or S,
    // say) is not reported. true decodes and validates every frame, as Stage 2 did.
    bool validate_all = false;
};

struct ReplayReport {
    std::uint64_t frames = 0;
    std::uint64_t decode_errors = 0;  // truncated + malformed + unsupported frames (skipped)
    // Frames whose type and length were checked but whose fields were not decoded, because the
    // filter had no use for them (StockFilter::try_skip). 0 with validate_all.
    std::uint64_t header_only = 0;
    FrameStatus final_status = FrameStatus::EndOfStream;
    std::string source_error;
    bool stopped_at_limit = false;
    bool stopped_early = false;  // ReplayOptions::stop_if returned true

    std::uint64_t applied_messages = 0;
    std::uint64_t invariant_checks = 0;
    std::uint64_t invariant_failures = 0;
    std::string first_invariant_error;

    std::uint64_t replay_problems = 0;  // StockFilter::problem_count() at the end
    bool stopped_on_error = false;      // stop_on_error was set and an error occurred
    std::string stop_reason;            // why, for stopped_on_error
    std::uint64_t snapshots_taken = 0;
    std::uint64_t snapshots_missed = 0;  // snapshot times the replay never reached

    // True if the source was read to a clean end (not cut short by a limit, a stop or an error).
    bool complete() const {
        return final_status == FrameStatus::EndOfStream && !stopped_at_limit && !stopped_early &&
               !stopped_on_error;
    }
};

// Parses an exchange-local time of day into nanoseconds since midnight (the ITCH timestamp
// scale): 24-hour "HH:MM", "HH:MM:SS" or "HH:MM:SS.fraction" (up to 9 digits; the hour may be
// one digit, "9:30"), or the same with an AM/PM suffix ("4:00 PM", "09:30AM"). nullopt for
// anything else, or a time past 24:00:00.
std::optional<std::uint64_t> parse_time_of_day(std::string_view text);

// Formats nanoseconds since midnight as HH:MM:SS.nnnnnnnnn.
std::string format_time_of_day(std::uint64_t ns);

// Reads `source` in order and feeds every decoded message to `sink`.
ReplayReport replay(ByteSource& source, StockFilter& sink, const ReplayOptions& options);

}  // namespace ob::itch
