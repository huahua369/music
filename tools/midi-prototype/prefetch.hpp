#pragma once

#include "synth.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <utility>

namespace midi_proto {

// Renders the whole timeline from frame zero on a worker thread into a
// thread-safe PCM spool. Playback consumes the published prefix; the worker
// never shares its FluidSynth instance with the audio thread.
class Prefetch final : public PcmPrefetchSource {
    friend struct PcmSpoolTestAccess;

public:
    struct Options {
        std::filesystem::path directory;
        std::uint64_t limit_bytes = PcmSpool::max_bytes;
    };

    Prefetch(const FluidApi& api, const Sequence& sequence, std::filesystem::path bank, Options options)
        : api_(api), sequence_(sequence), bank_(std::move(bank)),
          spool_({options.directory, options.limit_bytes}),
          limit_frames_(std::min(PcmSpool::max_bytes, options.limit_bytes) / PcmSpool::frame_bytes),
          worker_([this] { run(); }) {}

    ~Prefetch() override { stop(); }

    Prefetch(const Prefetch&) = delete;
    Prefetch& operator=(const Prefetch&) = delete;

    std::uint64_t frames() const override
    {
        return published_.load(std::memory_order_acquire);
    }

    std::size_t read(std::uint64_t frame, std::span<float> pcm) override
    {
        if (frame >= frames()) return 0;
        const auto n = spool_.read(frame, pcm);
        if (!n && spool_.failed())
            published_.store(0, std::memory_order_release); // Stop retrying a disabled spool.
        return n;
    }

    bool done() const { return done_.load(std::memory_order_acquire); }
    bool failed() const
    {
        return failed_.load(std::memory_order_acquire) || spool_.failed();
    }
    bool spool_failed() const { return spool_.failed(); }
    DWORD spool_error() const { return spool_.error(); }
    std::uint64_t spool_frames() const { return spool_.frames(); }
    bool truncated() const { return truncated_.load(std::memory_order_acquire); }

    std::string error() const
    {
        const std::lock_guard lock(wait_mutex_);
        return error_;
    }

    bool wait_for(std::uint64_t frame, std::chrono::milliseconds timeout)
    {
        std::unique_lock lock(wait_mutex_);
        wait_cv_.wait_for(lock, timeout, [&] {
            return frames() >= frame || done() || failed();
        });
        return frames() >= frame;
    }

    bool wait_done(std::chrono::milliseconds timeout)
    {
        std::unique_lock lock(wait_mutex_);
        return wait_cv_.wait_for(lock, timeout, [&] { return done(); });
    }

    void stop()
    {
        if (stop_.exchange(true, std::memory_order_acq_rel)) return;
        wait_cv_.notify_all();
        if (worker_.joinable()) worker_.join();
    }

private:
    void run()
    {
        try {
            Render render(api_, sequence_, bank_);
            std::array<float, 2 * 4096> pcm{};
            while (!stop_.load(std::memory_order_acquire)) {
                const auto n = render.pull(pcm);
                if (!n) break;
                const auto start = render.position() - n;
                spool_.append(start, std::span(pcm).first(2 * n));
                if (spool_.failed()) {
                    failed_.store(true, std::memory_order_release);
                    break;
                }
                const auto frames = spool_.frames();
                published_.store(frames, std::memory_order_release);
                wait_cv_.notify_all();
                if (frames >= limit_frames_) {
                    truncated_.store(true, std::memory_order_release);
                    break;
                }
            }
        } catch (const std::exception& e) {
            {
                const std::lock_guard lock(wait_mutex_);
                error_ = e.what();
                if (error_.empty()) error_ = "exception with empty message";
            }
            failed_.store(true, std::memory_order_release);
        } catch (...) {
            {
                const std::lock_guard lock(wait_mutex_);
                error_ = "unknown prefetch error";
            }
            failed_.store(true, std::memory_order_release);
        }
        done_.store(true, std::memory_order_release);
        wait_cv_.notify_all();
    }

    const FluidApi& api_;
    const Sequence& sequence_;
    std::filesystem::path bank_;
    PcmSpool spool_;
    const std::uint64_t limit_frames_;
    std::atomic<std::uint64_t> published_{0};
    std::atomic<bool> stop_{false};
    std::atomic<bool> done_{false};
    std::atomic<bool> failed_{false};
    std::atomic<bool> truncated_{false};
    mutable std::mutex wait_mutex_;
    std::condition_variable wait_cv_;
    std::string error_;
    std::thread worker_;
};

} // namespace midi_proto
