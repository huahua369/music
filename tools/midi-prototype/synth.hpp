#pragma once

#include "bank_snapshot.hpp"
#include "pcm_spool.hpp"
#include "smf.hpp"

#include <windows.h>
#include <fluidsynth.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace midi_proto {
namespace fs = std::filesystem;

inline fs::path exe_dir()
{
    std::wstring path(32768, L'\0');
    const DWORD size = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (!size || size >= path.size()) throw std::runtime_error("Cannot resolve executable path");
    path.resize(size);
    return fs::path(path).parent_path();
}

inline std::string utf8(const fs::path& path)
{
    const auto text = path.u8string();
    return {reinterpret_cast<const char*>(text.data()), text.size()};
}

struct ModuleDeleter {
    void operator()(HMODULE module) const { FreeLibrary(module); }
};

#define MIDI_PROTO_SYMBOLS(X) \
    X(fluid_version) X(fluid_audio_driver_register) X(new_fluid_settings) X(delete_fluid_settings) \
    X(fluid_settings_setnum) X(fluid_settings_setint) X(new_fluid_synth) X(delete_fluid_synth) \
    X(new_fluid_defsfloader) X(delete_fluid_sfloader) X(fluid_sfloader_set_callbacks) X(fluid_synth_add_sfloader) \
    X(fluid_synth_sfload) X(fluid_synth_write_float) X(fluid_synth_get_internal_bufsize) \
    X(fluid_synth_noteon) X(fluid_synth_noteoff) X(fluid_synth_cc) X(fluid_synth_program_change) \
    X(fluid_synth_program_select) X(fluid_synth_all_sounds_off) \
    X(fluid_synth_key_pressure) X(fluid_synth_channel_pressure) X(fluid_synth_pitch_bend) \
    X(fluid_synth_all_notes_off)

class FluidApi {
    std::unique_ptr<std::remove_pointer_t<HMODULE>, ModuleDeleter> module_;

    template <typename T>
    void bind(T& fn, const char* name)
    {
        const auto raw = GetProcAddress(module_.get(), name);
        if (!raw) throw std::runtime_error(std::string("MIDI runtime missing export: ") + name);
        static_assert(sizeof(fn) == sizeof(raw));
        std::memcpy(&fn, &raw, sizeof(fn)); // GetProcAddress ABI; type comes from the pinned header.
    }

public:
#define MIDI_PROTO_DECLARE(name) decltype(&::name) name = nullptr;
    MIDI_PROTO_SYMBOLS(MIDI_PROTO_DECLARE)
#undef MIDI_PROTO_DECLARE

    static const FluidApi& instance()
    {
        static const FluidApi api;
        return api;
    }

private:
    FluidApi()
    {
        const auto file = exe_dir() / L"midi-runtime" / MIDI_PROTO_FLUID_DLL;
        module_.reset(LoadLibraryExW(file.c_str(), nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32));
        if (!module_)
            throw std::runtime_error("MIDI runtime unavailable (Win32 " + std::to_string(GetLastError()) + ")");
#define MIDI_PROTO_BIND(name) bind(name, #name);
        MIDI_PROTO_SYMBOLS(MIDI_PROTO_BIND)
#undef MIDI_PROTO_BIND
        int major{}, minor{}, patch{};
        fluid_version(&major, &minor, &patch);
        if (major != 2 || minor < 6 || (minor == 6 && patch < 3))
            throw std::runtime_error("MIDI runtime must be ABI-compatible FluidSynth >= 2.6.3");

        // SDL owns the output. Skip FluidSynth's device probes before any settings/synth exist.
        // This is a module-global registration: nullptr would enable all drivers, not disable them.
        const char* no_audio_drivers[]{nullptr};
        if (fluid_audio_driver_register(no_audio_drivers) != FLUID_OK)
            throw std::runtime_error("Cannot configure FluidSynth for PCM-only rendering");
    }
};
#undef MIDI_PROTO_SYMBOLS

inline constexpr auto tail_frames = sample_rate / 2; // 500 ms fixed release window
inline constexpr unsigned release_fade_frames = 960; // last 20 ms taper to zero
inline constexpr unsigned pull_frames = 1024;

class BankLease {
    std::unique_ptr<void, FileDeleter> handle_;
public:
    using Identity = std::array<DWORD, 3>;
    Identity identity{};

    explicit BankLease(const fs::path& bank)
    {
        // Keep the same bank visible to all synth rebuilds during seek.
        // FILE_SHARE_READ disallows replacing or mutating the open file.
        const auto handle = CreateFileW(bank.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle != INVALID_HANDLE_VALUE) handle_.reset(handle);
        LARGE_INTEGER size{};
        BY_HANDLE_FILE_INFORMATION info{};
        std::array<char, 12> header{};
        DWORD got = 0;
        if (!handle_ || !GetFileInformationByHandle(handle_.get(), &info) ||
            !GetFileSizeEx(handle_.get(), &size) || size.QuadPart > 256 * 1024 * 1024 ||
            !ReadFile(handle_.get(), header.data(), static_cast<DWORD>(header.size()), &got, nullptr) ||
            got != header.size() || std::memcmp(header.data(), "RIFF", 4) != 0 ||
            std::memcmp(header.data() + 8, "sfbk", 4) != 0)
            throw std::runtime_error("Cannot load MIDI SoundFont: unavailable, too large or not RIFF sfbk: " + utf8(bank));
        identity = {info.dwVolumeSerialNumber, info.nFileIndexHigh, info.nFileIndexLow};
    }
};

class Render {
    const FluidApi& api_;
    const Sequence& sequence_;
    std::optional<BankLease> bank_;
    std::unique_ptr<fluid_settings_t, decltype(&::delete_fluid_settings)> settings_;
    std::unique_ptr<fluid_synth_t, decltype(&::delete_fluid_synth)> synth_;
    int soundfont_id_ = FLUID_FAILED;
    std::uint64_t frame_{};
    std::size_t event_{};
    bool released_{};

    void init_synth(bool verified)
    {
        if (!settings_ || api_.fluid_settings_setnum(settings_.get(), "synth.sample-rate", sample_rate) != FLUID_OK ||
            api_.fluid_settings_setint(settings_.get(), "synth.cpu-cores", 1) != FLUID_OK ||
            api_.fluid_settings_setint(settings_.get(), "synth.reverb.active", 0) != FLUID_OK ||
            api_.fluid_settings_setint(settings_.get(), "synth.chorus.active", 0) != FLUID_OK ||
            (verified && api_.fluid_settings_setint(settings_.get(), "synth.dynamic-sample-loading", 0) != FLUID_OK))
            throw std::runtime_error("Cannot configure FluidSynth");
        synth_.reset(api_.new_fluid_synth(settings_.get()));
        if (!synth_) throw std::runtime_error("Cannot create FluidSynth");
    }

    void dispatch(const Event& e)
    {
        auto* s = synth_.get();
        const int ch = e.status & 15;
        // A harmless note-off for a voice no longer playing is not a rendering error.
        switch (e.status >> 4) {
        case 8: api_.fluid_synth_noteoff(s, ch, e.a); break;
        case 9: if (e.b) api_.fluid_synth_noteon(s, ch, e.a, e.b);
                else api_.fluid_synth_noteoff(s, ch, e.a); break;
        case 10: api_.fluid_synth_key_pressure(s, ch, e.a, e.b); break;
        case 11: api_.fluid_synth_cc(s, ch, e.a, e.b); break;
        case 12: api_.fluid_synth_program_change(s, ch, e.a); break;
        case 13: api_.fluid_synth_channel_pressure(s, ch, e.a); break;
        case 14: api_.fluid_synth_pitch_bend(s, ch, e.a | (static_cast<int>(e.b) << 7)); break;
        }
    }

public:
    using EventObserver = void (*)(void*, const Event&, std::uint64_t);

    struct GmCoverage {
        static constexpr int velocity = 96;
        static constexpr int window_ms = 256;
        static constexpr float min_signal = 1e-5f;
        static constexpr auto frames = window_ms * sample_rate / 1000;
        static_assert(frames % pull_frames == 0);
        std::vector<int> undetected_programs;
        std::vector<int> undetected_percussion;
    };

    Render(const FluidApi& api, const Sequence& seq, const fs::path& bank,
        const BankLease::Identity* expected = nullptr)
        : api_(api), sequence_(seq), bank_(std::in_place, bank),
          settings_(api.new_fluid_settings(), api.delete_fluid_settings),
          synth_(nullptr, api.delete_fluid_synth)
    {
        if (expected && *expected != bank_->identity)
            throw std::runtime_error("MIDI SoundFont changed; reopen the track rather than reusing its timeline");
        init_synth(false);
        soundfont_id_ = api.fluid_synth_sfload(synth_.get(), utf8(bank).c_str(), 1);
        if (soundfont_id_ == FLUID_FAILED)
            throw std::runtime_error("Cannot load MIDI SoundFont: " + utf8(bank));
    }

    Render(const FluidApi& api, const Sequence& seq, const BankSnapshot& bank, BankReadScope::Evidence& result,
        decltype(&::fluid_synth_sfload) load_for_test = nullptr)
        : api_(api), sequence_(seq), settings_(api.new_fluid_settings(), api.delete_fluid_settings),
          synth_(nullptr, api.delete_fluid_synth)
    {
        int major{}, minor{}, micro{};
        api.fluid_version(&major, &minor, &micro);
        if (major != 2 || minor != 6 || micro != 3)
            throw std::runtime_error("Verified bank loading requires the audited FluidSynth 2.6.3");
        init_synth(true);
        std::unique_ptr<fluid_sfloader_t, decltype(&::delete_fluid_sfloader)> loader(
            api.new_fluid_defsfloader(settings_.get()), api.delete_fluid_sfloader);
        if (!loader || api.fluid_sfloader_set_callbacks(loader.get(), BankReadScope::open, BankReadScope::read,
                BankReadScope::seek, BankReadScope::tell, BankReadScope::close) != FLUID_OK)
            throw std::runtime_error("Cannot configure SoundFont snapshot loader");
        // The synth is new and owns the loader after registration.
        BankReadScope input(bank);
        api.fluid_synth_add_sfloader(synth_.get(), loader.release());
        const auto load = load_for_test ? load_for_test : api.fluid_synth_sfload;
        soundfont_id_ = load(synth_.get(), input.token(), 1);
        if (soundfont_id_ == FLUID_FAILED) throw BankRejected("sfload rejected the verified SoundFont");
        result = input.evidence;
        if (!result.opens || result.opens != result.closes || !result.sample_bytes ||
            result.low_bytes != bank.pool().low_bytes.count)
            throw std::runtime_error("FluidSynth did not finish reading the verified SoundFont");
    }

    static GmCoverage check_gm(const FluidApi& api, const fs::path& bank)
    {
        const Sequence empty;
        Render probe(api, empty, bank);
        auto* synth = probe.synth_.get();
        std::array<float, 2 * pull_frames> pcm{};
        const auto read = [&] {
            if (api.fluid_synth_write_float(synth, pull_frames, pcm.data(), 0, 2, pcm.data(), 1, 2) != FLUID_OK ||
                !std::all_of(pcm.begin(), pcm.end(), [](float x) { return std::isfinite(x); }))
                throw std::runtime_error("SoundFont audition render failed");
        };
        const auto sounds = [&](int channel, int bank_number, int program, int key) {
            // Program change may fall back to piano. Require this exact SoundFont/bank/preset.
            if (api.fluid_synth_program_select(synth, channel, probe.soundfont_id_, bank_number, program) != FLUID_OK)
                return false;
            const bool triggered = api.fluid_synth_noteon(synth, channel, key, GmCoverage::velocity) == FLUID_OK;
            bool audible = false;
            if (triggered) {
                for (unsigned block = 0; block < GmCoverage::frames / pull_frames && !audible; ++block) {
                    read();
                    audible = std::any_of(pcm.begin(), pcm.end(), [](float x) { return std::abs(x) > GmCoverage::min_signal; });
                }
            }
            // Read back after clearing the past voice; its tail must not mask a silent next preset.
            if (api.fluid_synth_all_sounds_off(synth, channel) != FLUID_OK)
                throw std::runtime_error("Cannot clear the SoundFont audition voice");
            read();
            if (std::any_of(pcm.begin(), pcm.end(), [](float x) { return x != 0; }))
                throw std::runtime_error("SoundFont audition voice did not clear");
            return audible;
        };
        GmCoverage coverage;
        for (int program = 0; program < 128; ++program)
            if (!sounds(0, 0, program, 60)) coverage.undetected_programs.push_back(program);
        for (int key = 35; key <= 81; ++key)
            if (!sounds(9, 128, 0, key)) coverage.undetected_percussion.push_back(key);
        return coverage;
    }

    std::uint64_t position() const { return frame_; }
    std::uint64_t total() const { return sequence_.end_frame + tail_frames; }
    int internal_block() const { return api_.fluid_synth_get_internal_bufsize(synth_.get()); }
    const BankLease::Identity& bank_identity() const { return bank_.value().identity; }

    std::size_t pull(std::span<float> out, EventObserver observe = nullptr, void* user = nullptr)
    {
        const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(total() - frame_, out.size() / 2));
        std::size_t done = 0;
        while (done < count) {
            while (event_ < sequence_.events.size() && sequence_.events[event_].frame == frame_) {
                const auto& e = sequence_.events[event_++];
                dispatch(e);
                if (observe) observe(user, e, frame_);
            }
            if (!released_ && frame_ == sequence_.end_frame) {
                for (int ch = 0; ch < 16; ++ch) {
                    api_.fluid_synth_cc(synth_.get(), ch, 64, 0); // sustain
                    api_.fluid_synth_cc(synth_.get(), ch, 66, 0); // sostenuto
                    api_.fluid_synth_all_notes_off(synth_.get(), ch);
                }
                released_ = true;
            }
            auto boundary = total();
            if (!released_) boundary = sequence_.end_frame;
            if (event_ < sequence_.events.size()) boundary = std::min(boundary, sequence_.events[event_].frame);
            const auto frames = static_cast<int>(std::min<std::uint64_t>(
                {count - done, boundary - frame_, pull_frames}));
            float* dst = out.data() + 2 * done;
            if (api_.fluid_synth_write_float(synth_.get(), frames, dst, 0, 2, dst, 1, 2) != FLUID_OK)
                throw std::runtime_error("FluidSynth PCM render failed");
            const auto taper = total() - release_fade_frames;
            for (auto i = frame_ < taper ? taper - frame_ : 0; i < static_cast<unsigned>(frames); ++i) {
                const auto gain = static_cast<float>(total() - frame_ - i - 1) / release_fade_frames;
                dst[2 * i] *= gain;
                dst[2 * i + 1] *= gain;
            }
            done += static_cast<unsigned>(frames);
            frame_ += static_cast<unsigned>(frames);
        }
        return done;
    }
};

// A background producer that has already rendered a contiguous prefix of the
// timeline. Playback prefers this PCM; missing frames keep the existing exact
// replay path and the producer continues in the background. An attached source
// must outlive the Playback.
class PcmPrefetchSource {
public:
    virtual ~PcmPrefetchSource() = default;
    virtual std::uint64_t frames() const = 0;
    virtual std::size_t read(std::uint64_t frame, std::span<float> pcm) = 0;
};

// Keep 4 seconds of exact PCM for revisiting recent positions. The miss path
// starts a fresh synth: clearing MIDI controllers alone would not reset every voice/sample buffer.
class Playback {
public:
    struct Sources { std::uint64_t file{}, ring{}, synth{}, preroll{}, prefetch{}; };

private:
    friend struct PcmSpoolTestAccess;
    static constexpr auto cache_frames = 4 * sample_rate;
    const FluidApi& api_;
    const Sequence& sequence_;
    fs::path bank_;
    std::unique_ptr<Render> render_;
    std::vector<float> cache_ = std::vector<float>(2 * cache_frames);
    PcmSpool spool_;
    PcmPrefetchSource* prefetch_ = nullptr;
    Sources sources_;
    std::uint64_t cursor_{};
    std::uint64_t rebuilds_{};

    std::uint64_t oldest() const
    {
        const auto end = render_->position();
        return end > cache_frames ? end - cache_frames : 0;
    }

    std::size_t produce(std::span<float> out, std::uint64_t retain_from = 0)
    {
        const auto start = render_->position();
        const auto frames = render_->pull(out);
        const auto skip = retain_from > start ? retain_from - start : 0;
        for (auto offset = static_cast<std::size_t>(std::min<std::uint64_t>(skip, frames)); offset < frames;) {
            const auto index = (start + offset) % cache_frames;
            const auto count = std::min<std::uint64_t>(frames - offset, cache_frames - index);
            std::copy_n(out.data() + 2 * offset, 2 * count, cache_.data() + 2 * index);
            offset += static_cast<std::size_t>(count);
        }
        return frames;
    }

    void align_synth(std::uint64_t target)
    {
        if (target < oldest()) {
            render_ = std::make_unique<Render>(api_, sequence_, bank_, &render_->bank_identity());
            ++rebuilds_;
        }
        // All events and voices still advance. Do not copy PCM that will already be
        // outside the ring when this synchronous seek returns.
        const auto retain_from = target > cache_frames ? target - cache_frames : 0;
        std::array<float, 2 * pull_frames> discard;
        while (render_->position() < target) {
            const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(target - render_->position(), pull_frames));
            sources_.preroll += produce(std::span(discard).first(n * 2), retain_from);
        }
    }

public:
    Playback(const FluidApi& api, const Sequence& sequence, fs::path bank, PcmSpool::Options spool = {})
        : api_(api), sequence_(sequence), bank_(fs::absolute(bank)),
          render_(std::make_unique<Render>(api_, sequence_, bank_)), spool_(std::move(spool)) {}

    std::uint64_t total() const { return render_->total(); }
    std::uint64_t seek_rebuilds() const { return rebuilds_; }
    std::uint64_t spool_frames() const { return spool_.frames(); }
    bool spool_failed() const { return spool_.failed(); }
    Sources sources() const { return sources_; }

    void attach_prefetch(PcmPrefetchSource* prefetch) { prefetch_ = prefetch; }

    std::uint64_t seek(std::uint64_t target)
    {
        target = std::min(target, total());
        const bool prepared = prefetch_ && target < prefetch_->frames();
        if (!prepared && (target >= oldest() || target >= spool_.frames())) align_synth(target);
        cursor_ = target;
        return cursor_;
    }

    std::size_t pull(std::span<float> out)
    {
        std::size_t done = 0;
        while (out.size() >= 2 && cursor_ < total()) {
            if (prefetch_ && cursor_ < prefetch_->frames()) {
                const auto n = prefetch_->read(cursor_, out);
                if (n) {
                    sources_.prefetch += n;
                    cursor_ += n;
                    done += n;
                    out = out.subspan(2 * n);
                    continue;
                }
            }
            std::size_t n{};
            const auto first_in_ring = oldest();
            if (cursor_ < first_in_ring) {
                const auto before_ring = std::min<std::uint64_t>(first_in_ring - cursor_, out.size() / 2);
                n = spool_.read(cursor_, out.first(static_cast<std::size_t>(2 * before_ring)));
                if (!n) {
                    // No committed file frame (or short/failed I/O). Regenerate
                    // from exactly this cursor, including any overwritten bytes.
                    align_synth(cursor_);
                    continue;
                }
                sources_.file += n;
            } else if (cursor_ < render_->position()) {
                const auto index = cursor_ % cache_frames;
                n = static_cast<std::size_t>(std::min({render_->position() - cursor_,
                    cache_frames - index, static_cast<std::uint64_t>(out.size() / 2)}));
                std::copy_n(cache_.data() + 2 * index, 2 * n, out.data());
                sources_.ring += n;
            } else {
                // A prepared seek only moved the cursor; if the prefetch ran
                // out or failed, rebuild the live synth at the cursor.
                if (render_->position() != cursor_) align_synth(cursor_);
                n = produce(out);
                spool_.append(cursor_, out.first(2 * n));
                sources_.synth += n;
            }
            cursor_ += n;
            done += n;
            out = out.subspan(2 * n);
        }
        return done;
    }
};
} // namespace midi_proto
