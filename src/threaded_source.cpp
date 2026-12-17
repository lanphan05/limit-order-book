#include "orderbook/threaded_source.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>

namespace ob::itch {

ThreadedSource::ThreadedSource(ByteSource& inner, std::size_t chunk_size, std::size_t chunks)
    : inner_(inner), ring_(std::max<std::size_t>(chunks, 2)) {
    for (Chunk& c : ring_) c.data.resize(std::max<std::size_t>(chunk_size, 1));
    thread_ = std::thread([this] { produce(); });
}

ThreadedSource::~ThreadedSource() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
    }
    not_full_.notify_all();
    thread_.join();
}

void ThreadedSource::produce() {
    using Clock = std::chrono::steady_clock;
    std::size_t tail = 0;  // next chunk to fill; only this thread uses it
    while (true) {
        {
            std::unique_lock<std::mutex> lock(mutex_);
            not_full_.wait(lock, [&] { return stop_ || filled_ < ring_.size(); });
            if (stop_) return;
        }
        // Slot `tail` is free: the consumer only reads chunks counted in filled_, so this thread
        // owns it until it is published below.
        Chunk& c = ring_[tail];
        std::size_t got_total = 0;
        std::ptrdiff_t got = 1;
        std::string error;
        try {
            while (got_total < c.data.size()) {
                const auto t0 = Clock::now();
                got = inner_.read(c.data.data() + got_total, c.data.size() - got_total);
                producer_ns_.fetch_add(
                    static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0)
                            .count()),
                    std::memory_order_relaxed);
                if (got <= 0) break;
                got_total += static_cast<std::size_t>(got);
            }
            if (got < 0) error = inner_.error();
        } catch (const std::exception& e) {
            got = -1;
            error = std::string("input thread failed: ") + e.what();
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (got_total > 0) {
                c.size = got_total;
                ++filled_;
                tail = (tail + 1) % ring_.size();
            }
            if (got <= 0) {
                done_ = true;
                failed_ = got < 0;
                error_ = std::move(error);
            }
        }
        not_empty_.notify_one();
        if (got <= 0) return;
    }
}

std::ptrdiff_t ThreadedSource::read(std::uint8_t* dst, std::size_t n) {
    if (n == 0) return 0;
    if (!holding_ || pos_ == ring_[head_].size) {
        std::unique_lock<std::mutex> lock(mutex_);
        if (holding_) {  // hand the used chunk back to the producer
            holding_ = false;
            head_ = (head_ + 1) % ring_.size();
            --filled_;
            not_full_.notify_one();
        }
        not_empty_.wait(lock, [&] { return filled_ > 0 || done_; });
        if (filled_ == 0) return failed_ ? -1 : 0;  // everything delivered
        holding_ = true;
        pos_ = 0;
    }
    const Chunk& c = ring_[head_];
    const std::size_t count = std::min(n, c.size - pos_);
    std::memcpy(dst, c.data.data() + pos_, count);
    pos_ += count;
    return static_cast<std::ptrdiff_t>(count);
}

std::string ThreadedSource::error() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return error_;
}

}  // namespace ob::itch
