#pragma once

// ThreadedSource: reads another ByteSource on a background thread (Stage 3, step 1a).
//
// The day's file spends about 80% of a single-ticker replay inside gunzip. Reading on a second
// thread lets gunzip of the next chunk overlap with framing, decoding and the books on the
// replay thread, so the replay takes about as long as the slower of the two instead of their
// sum.
//
// Bytes come out exactly as the inner source produced them, in order. The handoff is a ring of
// `chunks` buffers of `chunk_size` bytes, guarded by one mutex and two condition variables.
// The lock is taken once per chunk (1 MiB by default), never per byte or per message. The inner
// source is only ever touched by the background thread.
//
// End of data and errors keep the inner source's meaning: bytes read before an error are
// delivered first, then read() returns -1 and error() returns the inner source's message.
// Destroying a ThreadedSource before the end stops and joins the thread.

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "orderbook/itch_stream.hpp"

namespace ob::itch {

class ThreadedSource final : public ByteSource {
  public:
    explicit ThreadedSource(ByteSource& inner, std::size_t chunk_size = std::size_t{1} << 20,
                            std::size_t chunks = 8);
    ~ThreadedSource() override;
    ThreadedSource(const ThreadedSource&) = delete;
    ThreadedSource& operator=(const ThreadedSource&) = delete;

    std::ptrdiff_t read(std::uint8_t* dst, std::size_t n) override;
    std::string error() const override;

    // Time the background thread spent inside the inner source's read() (gunzip + file I/O).
    std::uint64_t producer_ns() const { return producer_ns_.load(std::memory_order_relaxed); }

  private:
    struct Chunk {
        std::vector<std::uint8_t> data;
        std::size_t size = 0;
    };

    void produce();  // background thread body

    ByteSource& inner_;
    std::vector<Chunk> ring_;

    // Guarded by mutex_.
    mutable std::mutex mutex_;
    std::condition_variable not_empty_;
    std::condition_variable not_full_;
    std::size_t filled_ = 0;  // chunks ready for the consumer
    bool done_ = false;       // the producer has finished (end of data or error)
    bool failed_ = false;     // ...because of an error
    bool stop_ = false;       // the consumer is going away
    std::string error_;

    // Consumer side only.
    std::size_t head_ = 0;  // chunk being consumed
    std::size_t pos_ = 0;   // next byte in it
    bool holding_ = false;  // head_ is a filled chunk owned by the consumer

    std::atomic<std::uint64_t> producer_ns_{0};
    std::thread thread_;  // last: started once everything above exists
};

}  // namespace ob::itch
