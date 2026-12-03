#pragma once

#include "bank_gate.hpp"
#include "pcm_spool.hpp"

#include <bcrypt.h>
#include <fluidsynth.h>

#include <cstdio>
#include <cstring>
#include <new>
#include <optional>
#include <vector>

namespace midi_proto {

enum class BankSource { shipped_sf3, user_pcm_sf2 };

template <class Attempt, class Notify>
void try_soundfont(const std::optional<std::filesystem::path>& user, const std::filesystem::path& shipped,
    Attempt&& attempt, Notify&& notify)
{
    if (user) {
        try {
            attempt(*user, BankSource::user_pcm_sf2);
            return;
        } catch (const BankRejected& error) {
            notify(error);
        }
    }
    attempt(shipped, BankSource::shipped_sf3);
}

class BankSnapshot {
    const std::vector<std::uint8_t> bytes_;
    const bank_gate::SamplePool pool_;

    static std::vector<std::uint8_t> read(const std::filesystem::path& path, BankSource source)
    {
        const auto raw = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
            OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (raw == INVALID_HANDLE_VALUE) throw BankRejected("Cannot open SoundFont");
        const std::unique_ptr<void, FileDeleter> file(raw);
        LARGE_INTEGER size{};
        BY_HANDLE_FILE_INFORMATION info{};
        constexpr auto cap = 256ll * 1024 * 1024;
        if (GetFileType(raw) != FILE_TYPE_DISK || !GetFileInformationByHandle(raw, &info) ||
            (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
            !GetFileSizeEx(raw, &size) || size.QuadPart < 12 || size.QuadPart > cap)
            throw BankRejected("SoundFont is not a bounded regular file");

        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size.QuadPart));
        const auto total = static_cast<DWORD>(bytes.size());
        for (DWORD offset = 0, got = 0; offset < total; offset += got) {
            if (!ReadFile(raw, bytes.data() + offset, total - offset, &got, nullptr) || !got)
                throw BankRejected("Cannot read complete SoundFont");
        }

        if (source == BankSource::shipped_sf3) {
            // MuseScore_General 0.2.0, exact 39,900,972-byte distribution asset.
            constexpr std::array<std::uint8_t, 32> approved{
                0x5b, 0x85, 0xb6, 0xc2, 0xc6, 0x1d, 0x10, 0xb2, 0xb9, 0x1c, 0xdd, 0xd4, 0x1e, 0xfc, 0xce, 0x7b,
                0x25, 0xcd, 0x31, 0xc8, 0x27, 0x1d, 0x51, 0x1c, 0x73, 0xaf, 0xaf, 0xbe, 0xf2, 0x0b, 0x6f, 0xa3};
            std::array<std::uint8_t, approved.size()> digest{};
            if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, bytes.data(), total, digest.data(),
                    static_cast<ULONG>(digest.size())) != 0)
                throw std::runtime_error("Cannot compute SoundFont SHA-256");
            if (digest != approved) throw BankRejected("Default SF3 SHA-256 mismatch");
        }
        return bytes;
    }

    static bank_gate::SamplePool inspect(bank_gate::Bytes bytes, BankSource source)
    {
        if (source == BankSource::user_pcm_sf2) return bank_gate::inspect_pcm(bytes);
        // Only inspect these offsets after authentication. Purpose: witness sample I/O.
        auto riff = bank_gate::soundfont(bytes);
        (void)riff.list("INFO");
        bank_gate::Reader sdta{riff.list("sdta")};
        return {bank_gate::region(bytes, sdta.expect("smpl")), {}};
    }

public:
    BankSnapshot(const std::filesystem::path& path, BankSource source)
        : bytes_(read(path, source)), pool_(inspect(bytes_, source)) {}

    std::size_t size() const { return bytes_.size(); }
    const bank_gate::SamplePool& pool() const { return pool_; }
    bank_gate::Bytes bytes() const { return bytes_; }
};

// In FluidSynth 2.6.3 eager mode, opens/reads/closes finish synchronously.
// Only the constructor of a new Render creates a scope; dynamic loads are disabled.
class BankReadScope {
    static inline std::atomic<std::uint64_t> serial_{};
    static inline thread_local BankReadScope* current_{};
    const BankSnapshot& bank_;
    const std::string token_;
    BankReadScope* const previous_;

    struct Cursor {
        BankReadScope& owner;
        std::size_t position{};
    };

    static std::size_t overlap(bank_gate::Range region, std::size_t begin, std::size_t count)
    {
        const auto left = std::max(region.start, begin);
        const auto right = std::min(region.start + region.count, begin + count);
        return right > left ? right - left : 0;
    }

public:
    struct Evidence {
        std::size_t opens{}, closes{};
        std::uint64_t sample_bytes{}, low_bytes{};
    };
    Evidence evidence{};

    explicit BankReadScope(const BankSnapshot& bank)
        // No valid Win32 filename, and no original path for stock loaders.
        // Fresh name per load: FluidSynth also keys its global sample cache on it.
        : bank_(bank), token_("|midi-bank-" + std::to_string(serial_.fetch_add(1)) + "|"),
          previous_(std::exchange(current_, this)) {}

    BankReadScope(const BankReadScope&) = delete;
    BankReadScope& operator=(const BankReadScope&) = delete;
    ~BankReadScope() { current_ = previous_; }
    const char* token() const { return token_.c_str(); }

    static void* open(const char* name) noexcept
    {
        auto* scope = current_;
        if (!scope || !name || scope->token_ != name) return nullptr;
        auto* cursor = new (std::nothrow) Cursor{*scope};
        if (cursor) ++scope->evidence.opens;
        return cursor;
    }

    static int read(void* out, fluid_long_long_t count, void* handle) noexcept
    {
        auto& cursor = *static_cast<Cursor*>(handle);
        const auto bytes = cursor.owner.bank_.bytes();
        if (count < 0 || count > static_cast<fluid_long_long_t>(bytes.size() - cursor.position))
            return FLUID_FAILED;
        if (!count) return FLUID_OK;
        if (!out) return FLUID_FAILED;
        const auto length = static_cast<std::size_t>(count);
        std::memcpy(out, bytes.data() + cursor.position, length);
        auto& stats = cursor.owner.evidence;
        const auto pool = cursor.owner.bank_.pool();
        stats.sample_bytes += overlap(pool.samples, cursor.position, length);
        stats.low_bytes += overlap(pool.low_bytes, cursor.position, length);
        cursor.position += length;
        return FLUID_OK;
    }

    static int seek(void* handle, fluid_long_long_t offset, int origin) noexcept
    {
        auto& cursor = *static_cast<Cursor*>(handle);
        const auto size = static_cast<fluid_long_long_t>(cursor.owner.bank_.size());
        fluid_long_long_t base = 0;
        if (origin == SEEK_CUR) base = static_cast<fluid_long_long_t>(cursor.position);
        else if (origin == SEEK_END) base = size;
        else if (origin != SEEK_SET) return FLUID_FAILED;
        if (offset < -base || offset > size - base) return FLUID_FAILED;
        cursor.position = static_cast<std::size_t>(base + offset);
        return FLUID_OK;
    }

    static fluid_long_long_t tell(void* handle) noexcept
    {
        return static_cast<fluid_long_long_t>(static_cast<Cursor*>(handle)->position);
    }

    static int close(void* handle) noexcept
    {
        auto* cursor = static_cast<Cursor*>(handle);
        ++cursor->owner.evidence.closes;
        delete cursor;
        return FLUID_OK;
    }
};

} // namespace midi_proto
