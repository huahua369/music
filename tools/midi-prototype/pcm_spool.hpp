#pragma once

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <utility>

namespace midi_proto {

struct FileDeleter {
    void operator()(HANDLE handle) const { CloseHandle(handle); }
};

// A private, single-owner prefix of interleaved stereo float PCM. File length
// is not a validity marker; only a full successful write commits frames.
class PcmSpool {
public:
    static constexpr std::uint64_t max_bytes = 128ull * 1024 * 1024;
    static constexpr std::uint64_t frame_bytes = 8;
    static_assert(sizeof(float) * 2 == frame_bytes);

    struct Options {
        std::filesystem::path directory;
        std::uint64_t limit_bytes = max_bytes;
    };

    explicit PcmSpool(Options options)
        : directory_(std::move(options.directory)),
          limit_(std::min(max_bytes, options.limit_bytes) / frame_bytes) {}

    std::uint64_t frames() const
    {
        const std::lock_guard lock(mutex_);
        return end_;
    }

    bool failed() const
    {
        const std::lock_guard lock(mutex_);
        return failed_;
    }

    DWORD error() const
    {
        const std::lock_guard lock(mutex_);
        return error_;
    }

    // A background prefetch thread may append while the audio thread reads.
    // The mutex serializes the shared file pointer; calls are short (one block).
    void append(std::uint64_t frame, std::span<const float> pcm)
    {
        const std::lock_guard lock(mutex_);
        if (directory_.empty() || failed_ || frame != end_ || end_ == limit_) return;
        const auto n = std::min<std::uint64_t>(pcm.size() / 2, limit_ - end_);
        if (!n) return;
        const auto bytes = static_cast<DWORD>(byte_offset(n));
        DWORD written{};
        if ((!handle_ && !open()) || !position(frame) ||
            !io_->write(handle_.get(), pcm.data(), bytes, &written, nullptr) || written != bytes) {
            disable();
            return;
        }
        end_ += n;
    }

    std::size_t read(std::uint64_t frame, std::span<float> pcm)
    {
        const std::lock_guard lock(mutex_);
        if (frame >= end_) return 0;
        const auto n = std::min<std::uint64_t>(pcm.size() / 2, end_ - frame);
        if (!n) return 0;
        const auto bytes = static_cast<DWORD>(byte_offset(n));
        DWORD got{};
        if (!position(frame) || !io_->read(handle_.get(), pcm.data(), bytes, &got, nullptr) || got != bytes) {
            disable();
            return 0; // Caller must refill the same span before returning PCM.
        }
        return static_cast<std::size_t>(n);
    }

private:
    friend struct PcmSpoolTestAccess;
    struct Io {
        decltype(&::SetFilePointerEx) seek = ::SetFilePointerEx;
        decltype(&::ReadFile) read = ::ReadFile;
        decltype(&::WriteFile) write = ::WriteFile;
    };
    static inline const Io native_io_{};
    static inline std::atomic<std::uint64_t> serial_{};
    const Io* io_ = &native_io_;
    std::filesystem::path directory_;
    const std::uint64_t limit_;
    std::unique_ptr<void, FileDeleter> handle_;
    mutable std::mutex mutex_;
    std::uint64_t end_{};
    bool failed_{};
    DWORD error_{};

    static constexpr std::uint64_t byte_offset(std::uint64_t frame) { return frame * frame_bytes; }

    static std::filesystem::path name(const std::filesystem::path& dir, std::uint64_t serial)
    {
        return dir / (L"midi-pcm-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(serial) + L".tmp");
    }

    bool open()
    {
        for (int attempt = 0; attempt < 16; ++attempt) {
            const auto path = name(directory_, serial_.fetch_add(1, std::memory_order_relaxed));
            const auto h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                handle_.reset(h);
                return true;
            }
            if (GetLastError() != ERROR_FILE_EXISTS) break;
        }
        return false;
    }

    bool position(std::uint64_t frame) const
    {
        LARGE_INTEGER offset{};
        offset.QuadPart = static_cast<LONGLONG>(byte_offset(frame));
        return io_->seek(handle_.get(), offset, nullptr, FILE_BEGIN) != FALSE;
    }

    void disable()
    {
        if (!error_) error_ = GetLastError();
        handle_.reset();
        end_ = 0;
        failed_ = true;
    }
};

} // namespace midi_proto
