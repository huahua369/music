#include "prefetch.hpp"

#include <psapi.h>
#ifdef MIDI_PROTO_AUDIO
#include <SDL3/SDL.h>
#endif

#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <functional>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <limits>
#include <string_view>

namespace midi_proto {
struct PcmSpoolTestAccess {
    enum class Fault { seek, read, short_read, write, short_write };
    static inline Fault fault;
    static inline unsigned calls;

    static BOOL WINAPI seek(HANDLE h, LARGE_INTEGER at, PLARGE_INTEGER result, DWORD method)
    {
        ++calls;
        return fault == Fault::seek ? FALSE : SetFilePointerEx(h, at, result, method);
    }
    static BOOL WINAPI read(HANDLE h, LPVOID dst, DWORD n, LPDWORD got, LPOVERLAPPED ov)
    {
        ++calls;
        if (fault == Fault::read) return FALSE;
        return ReadFile(h, dst, fault == Fault::short_read ? n - 1 : n, got, ov);
    }
    static BOOL WINAPI write(HANDLE h, LPCVOID src, DWORD n, LPDWORD got, LPOVERLAPPED ov)
    {
        ++calls;
        if (fault == Fault::write) return FALSE;
        return WriteFile(h, src, fault == Fault::short_write ? n - 1 : n, got, ov);
    }
    static void inject(Playback& p, Fault f)
    {
        static const PcmSpool::Io io{seek, read, write};
        fault = f;
        calls = 0;
        p.spool_.io_ = &io;
    }
    static void inject(Prefetch& p, Fault f)
    {
        static const PcmSpool::Io io{seek, read, write};
        fault = f;
        calls = 0;
        p.spool_.io_ = &io;
    }
    static std::int64_t size(const Playback& p)
    {
        LARGE_INTEGER size{};
        return GetFileSizeEx(p.spool_.handle_.get(), &size) ? size.QuadPart : -1;
    }
    static fs::path next_name(const fs::path& dir) { return PcmSpool::name(dir, PcmSpool::serial_.load()); }
    static_assert(PcmSpool::byte_offset(4 * 60 * 60 * sample_rate) == 5'529'600'000ull);
};
} // namespace midi_proto

namespace {
using namespace midi_proto;
using Clock = std::chrono::steady_clock;
using Milliseconds = std::chrono::duration<double, std::milli>;
static_assert(FLUIDSYNTH_VERSION_MAJOR == 2 && FLUIDSYNTH_VERSION_MINOR == 6 && FLUIDSYNTH_VERSION_MICRO == 3);

void require(bool condition, std::string_view message)
{
    if (!condition) throw std::runtime_error(std::string(message));
}

double elapsed(Clock::time_point start) { return Milliseconds(Clock::now() - start).count(); }

#ifdef MIDI_PROTO_AUDIO
std::uint64_t pcm_position(std::wstring_view text)
{
    const auto narrow = utf8(fs::path(text));
    std::uint64_t value = 0;
    const auto [end, ec] = std::from_chars(narrow.data(), narrow.data() + narrow.size(), value);
    require(ec == std::errc{} && end == narrow.data() + narrow.size() && value <= 4 * 60 * 60 * 1000ull + 500,
        "Invalid seek time in milliseconds");
    return value * sample_rate / 1000;
}
#endif

std::uint64_t private_bytes()
{
    PROCESS_MEMORY_COUNTERS_EX counters{};
    counters.cb = sizeof(counters);
    if (!GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters)))
        throw std::runtime_error("Cannot measure process private bytes");
    return counters.PrivateUsage;
}

double process_cpu_ms()
{
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user))
        throw std::runtime_error("Cannot measure process CPU time");
    const auto value = [](FILETIME time) {
        return (std::uint64_t{time.dwHighDateTime} << 32) | time.dwLowDateTime;
    };
    return (value(kernel) + value(user)) / 10'000.0;
}

std::vector<float> render_reference(Render& render, Render::EventObserver observer = nullptr, void* user = nullptr)
{
    // Only used by the short synthetic tests; not a playback strategy.
    require(render.total() < 30 * sample_rate, "Reference fixture exceeds 30 seconds");
    std::vector<float> pcm(static_cast<std::size_t>(render.total() * 2));
    std::size_t offset = 0;
    while (offset < pcm.size()) {
        const auto n = render.pull(std::span(pcm).subspan(offset, std::min<std::size_t>(1554, pcm.size() - offset)), observer, user);
        require(n > 0, "Unexpected EOS");
        offset += 2 * n;
    }
    std::array<float, 2> unused{};
    require(render.pull(unused) == 0, "No definite EOS");
    require(std::all_of(pcm.begin(), pcm.end(), [](float x) { return std::isfinite(x); }), "PCM not finite");
    return pcm;
}

float peak(std::span<const float> data)
{
    float p = 0;
    for (float sample : data) p = std::max(p, std::abs(sample));
    return p;
}

void verified_render(const fs::path& midi, const fs::path& fallback, BankSource fallback_source,
    const std::optional<fs::path>& user)
{
    const auto sequence = read_smf(midi);
    require(sequence.end_frame + tail_frames < 30 * sample_rate, "Verified render needs a fixture shorter than 30 seconds");
    const auto attempt = [&](const fs::path& path, BankSource source) {
        const char* bank_name = source == BankSource::user_pcm_sf2 ? "user-pcm" :
            source == BankSource::prototype_gervill ? "default-gervill" : "default-sf3";
        const auto before = private_bytes();
        const auto start = Clock::now();
        const BankSnapshot bank(path, source); // A refusal here never calls FluidSynth.
        const auto gate_ms = elapsed(start);
        const auto with_snapshot = private_bytes();
        const auto& api = FluidApi::instance();
        BankReadScope::Evidence io;
        const auto load = Clock::now();
        Render render(api, sequence, bank, io);
        const auto load_ms = elapsed(load);
        const auto loaded = private_bytes();
        const auto pcm = render_reference(render);
        std::cout << "verified-render: bank=" << bank_name
            << " frames=" << pcm.size() / 2 << " peak=" << peak(pcm)
            << " gate_ms=" << gate_ms << " load_ms=" << load_ms << " snapshot_bytes=" << bank.size()
            << " private_bytes=" << before << '/' << with_snapshot << '/' << loaded
            << " callbacks=" << io.opens << '/' << io.closes
            << " sample_bytes=" << io.sample_bytes << " low_bytes=" << io.low_bytes << '\n';
    };
    try_soundfont(user, fallback, fallback_source, attempt, [](const BankRejected& error) {
        std::cerr << "verified-render: user bank rejected: " << error.what() << "; trying checked default\n";
    });
}

std::size_t onset(std::span<const float> data)
{
    const auto first = std::find_if(data.begin(), data.end(), [](float f) { return std::abs(f) > 1e-5f; });
    require(first != data.end(), "Missing note onset in PCM");
    return static_cast<std::size_t>(first - data.begin()) / 2;
}

void check_window(Playback& player, std::span<const float> expected, std::uint64_t target)
{
    require(player.seek(target) == std::min(target, player.total()), "Seek position incorrect");
    std::array<float, 516> out{};
    const auto frames = player.pull(out);
    require(frames == std::min(expected.size(), out.size()) / 2, "Seek read length incorrect");
    for (std::size_t i = 0; i < frames * 2; ++i)
        require(std::abs(out[i] - expected[i]) < 2e-6f, "Seek PCM differs from continuous render");
}

void check_target(Playback& player, std::span<const float> reference, std::uint64_t target)
{
    const auto offset = std::min<std::uint64_t>(reference.size(), target * 2);
    check_window(player, reference.subspan(static_cast<std::size_t>(offset)), target);
}

void pull_frames_until(Playback& player, std::uint64_t n)
{
    std::array<float, 2 * pull_frames> buffer;
    while (n) {
        const auto request = static_cast<std::size_t>(std::min<std::uint64_t>(n, pull_frames));
        require(player.pull(std::span(buffer).first(2 * request)) == request, "Short PCM fill");
        n -= request;
    }
}

void check_polyphonic_seek(const fs::path& bank, const FluidApi& api)
{
    // Force the mixer to retire voices while other channels are still sounding.
    // Fixed velocity patterns reproduce the accumulation-order change with larger pre-roll blocks.
    constexpr std::array<std::string_view, 16> patterns{
        "2022211222222211", "2220201202022222", "2222120012122222", "2222222212202222",
        "2222202212222002", "0202102220022022", "2221020002201222", "1202221222222222",
        "2222222122222220", "", "2202222102222222", "2202020222222221",
        "1222222002221221", "1212222002222121", "2221222100212212", "2022212222222222"};
    constexpr std::array<std::uint8_t, 3> velocities{90, 110, 127};
    Sequence sequence;
    sequence.end_frame = 12'288;
    for (std::uint8_t ch = 0; ch < 16; ++ch) {
        if (ch == 9) continue;
        sequence.events.push_back({0, static_cast<std::uint8_t>(0xc0 | ch), 19, 0});
        const auto cc = static_cast<std::uint8_t>(0xb0 | ch);
        const auto volume = static_cast<std::uint8_t>(ch == 0 || ch == 8 || ch == 14 ? 90 : 127);
        sequence.events.push_back({0, cc, 7, volume});
        sequence.events.push_back({0, cc, 10, 127});
        std::uint8_t key = 70;
        for (const auto digit : patterns[ch])
            sequence.events.push_back({0, static_cast<std::uint8_t>(0x90 | ch), key++, velocities[digit - '0']});
    }
    sequence.events.push_back({8192, 0xb2, 120, 0});
    sequence.events.push_back({8192, 0xb7, 120, 0});
    Render linear(api, sequence, bank);
    const auto reference = render_reference(linear);
    constexpr std::uint64_t target = 10'800;
    require(peak(std::span(reference).subspan(2 * target, 516)) > 1e-3f, "Polyphonic seek window was silent");
    Playback player(api, sequence, bank);
    require(player.seek(sequence.end_frame) == sequence.end_frame, "Incomplete polyphonic pre-roll");
    check_target(player, reference, target);
    std::cout << "polyphony: cached PCM matched after two channels stopped sounding\n";
}

void check_far_seek(const fs::path& file, const fs::path& bank, const FluidApi& api)
{
    const auto sequence = read_smf(file);
    constexpr std::uint64_t far_target = 179 * sample_rate + 513;
    constexpr std::uint64_t first_cached = far_target - 4 * sample_rate;
    Render linear(api, sequence, bank);
    std::array<float, 1554> block{};
    const auto reference_window = [&](std::uint64_t at, std::span<float> out) {
        while (linear.position() < at) {
            const auto frames = static_cast<std::size_t>(
                std::min<std::uint64_t>(block.size() / 2, at - linear.position()));
            require(linear.pull(std::span(block).first(2 * frames)) == frames, "Short continuous reference");
        }
        require(linear.pull(out) * 2 == out.size() && peak(out) > 1e-3f, "Far-seek reference is short or silent");
    };
    std::array<float, 518> edge{};
    std::array<float, 516> far_pcm{};
    reference_window(first_cached - 1, edge);
    reference_window(far_target, far_pcm);
    Playback player(api, sequence, bank);
    require(player.seek(far_target) == far_target, "Far seek did not arrive");
    check_window(player, std::span(edge).subspan(2), first_cached);
    require(player.seek_rebuilds() == 0, "First retained frame did not hit the cache");
    // The cached read above did not advance the synth, so this is exactly one frame before oldest().
    check_window(player, edge, first_cached - 1);
    require(player.seek_rebuilds() == 1, "One frame before the cache did not rebuild synth state");
    check_window(player, far_pcm, far_target);
    std::cout << "far seek: continuous PCM matched at 179 s and both sides of the four-second cache boundary\n";
}

void selftest(const fs::path& samples, const fs::path& bank, const FluidApi& api)
{
    const auto dense = read_smf(samples / L"dense.mid");
    const auto impulse = read_smf(samples / L"onset.mid");
    require(dense.end_frame == 1'025'500, "Dense fixture duration must be 21.364583 s");
    require(dense.events.size() == 2, "Dense fixture must emit exactly two channel events");
    // 500 pairs of (20*500000 + 20*520000) / 480 us = 21.25 s.
    constexpr std::uint64_t note_frame = 1'020'000;
    Render dense_render(api, dense, bank);
    std::vector<std::uint64_t> dispatch;
    const auto actual = render_reference(dense_render, [](void* user, const Event&, std::uint64_t frame) {
        static_cast<std::vector<std::uint64_t>*>(user)->push_back(frame);
    }, &dispatch);
    require(dispatch == std::vector<std::uint64_t>{note_frame, 1'025'000}, "Actual dense tempo dispatch frame drifted");
    const int block = dense_render.internal_block();
    require(block > 0, "Invalid FluidSynth internal block size");
    Render impulse_render(api, impulse, bank);
    const auto base = render_reference(impulse_render);
    const auto observed_delay = static_cast<std::int64_t>(onset(actual)) - static_cast<std::int64_t>(onset(base))
        - static_cast<std::int64_t>(note_frame);
    require(std::abs(observed_delay) <= block, "Acoustic onset outside one synth block");
    std::cout << "tempo: dispatch=" << dispatch.front() << ", onset error=" << observed_delay
              << " frames, synth block=" << block << '\n';

    const auto musical = read_smf(samples / L"多轨.mid");
    require(musical.end_frame == 6 * sample_rate, "SMF1 EOT/time conversion incorrect");
    // At tick 0, the program change in track 1 must precede track 2's note on.
    require(musical.events.size() >= 2 && musical.events[0].status == 0xc0 && musical.events[1].status == 0x90,
        "Same-tick cross-track event ordering incorrect");
    Render linear(api, musical, bank);
    require(linear.total() == 312'000, "Expected exactly 500 ms beyond the six-second EOT");
    const auto reference = render_reference(linear);
    {
        // On the reference file the organ program is set one complete synth block before note-on.
        const auto organ = read_smf(samples / L"organ.mid");
        Render organ_render(api, organ, bank);
        std::array<float, 2 * (64 + 256)> pcm{};
        require(organ_render.pull(pcm) == pcm.size() / 2, "Short organ reference");
        const auto aligned = std::span(pcm).subspan(2 * 64);
        float piano_difference = 0;
        for (std::size_t i = 0; i < aligned.size(); ++i) {
            require(std::abs(reference[i] - aligned[i]) < 2e-6f, "Cross-track program order changed the note's PCM");
            piano_difference = std::max(piano_difference, std::abs(reference[i] - base[i]));
        }
        require(piano_difference > 1e-3f, "Same-tick program test is indistinguishable from the default program");
    }
    require(peak(std::span(reference).subspan(2 * 28'000, 4096)) > 1e-3f, "Sustain did not cover the seek window");
    require(peak(std::span(reference).subspan(2 * 120'000, 4096)) > 1e-3f, "GM percussion did not produce PCM");
    require(peak(std::span(reference).subspan(2 * 191'950, 2 * 50)) > 1e-3f &&
        peak(std::span(reference).subspan(2 * 192'000, 2 * 158)) > 1e-3f &&
        peak(std::span(reference).subspan(2 * 192'158, 2 * 50)) > 1e-3f,
        "Ring wrap and cache-to-render splice must cover audible PCM");
    require(peak(std::span(reference).subspan(static_cast<std::size_t>(2 * musical.end_frame), 4096)) > 1e-3f,
        "Last note did not reach the release tail");
    require(reference[reference.size() - 1] == 0 && reference[reference.size() - 2] == 0, "Tail did not taper to zero");
    Playback playback(api, musical, bank);
    const auto writable = CreateFileW(bank.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    const auto write_error = GetLastError();
    if (writable != INVALID_HANDLE_VALUE) CloseHandle(writable);
    require(writable == INVALID_HANDLE_VALUE && write_error == ERROR_SHARING_VIOLATION,
        "SoundFont can be mutated while its PCM is cached");
    for (const std::uint64_t target : {0, 28'000, 124'777, 126'000, 121'000, 191'900, 191'950,
            288'500, 311'999, 312'000, 312'001, 28'000, 0})
        check_target(playback, reference, target);
    std::cout << "seek: reference PCM matched (sustain, drum, program order, cache wrap/splice, miss, 500 ms tail and EOF)\n";

    for (const auto& [file, kind] : std::array{
        std::pair{L"format2.mid", ErrorKind::unsupported}, std::pair{L"smpte.mid", ErrorKind::unsupported},
        std::pair{L"zero-ppqn.mid", ErrorKind::malformed}, std::pair{L"no-eot.mid", ErrorKind::malformed},
        std::pair{L"truncated.mid", ErrorKind::malformed}, std::pair{L"tracks129.mid", ErrorKind::limit},
        std::pair{L"too-long.mid", ErrorKind::limit}}) {
        bool rejected = false;
        try { (void) read_smf(samples / file); }
        catch (const SmfError& error) { rejected = error.kind == kind; }
        require(rejected, "Incorrect rejection for " + utf8(samples / file));
    }
    require(read_smf(samples / L"tracks128.mid").end_frame == 0, "128 tracks must be accepted");
    std::cout << "parser: SMF 0/1, 128/129 tracks, SMPTE/format 2 and malformed/limit cases checked\n";
    check_polyphonic_seek(bank, api);
    check_far_seek(samples / L"long.mid", bank, api);
}

void pcmtest(const fs::path& samples, const fs::path& directory, const fs::path& bank, const FluidApi& api)
{
    const auto seq = read_smf(samples / L"多轨.mid");
    Render linear(api, seq, bank);
    const auto reference = render_reference(linear);
    const auto count_files = [&] {
        return std::distance(fs::directory_iterator(directory), fs::directory_iterator());
    };
    const auto before = count_files();
    constexpr auto warm = 5 * sample_rate;
    constexpr auto target = sample_rate - 1; // One frame before the RAM ring at warm.
    require(peak(std::span(reference).subspan(2 * target, 516)) > 1e-5f, "Silent disk test window");

    {
        // CREATE_NEW may encounter an existing name from an earlier process.
        const auto collision = PcmSpoolTestAccess::next_name(directory);
        const auto h = CreateFileW(collision.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_NEW,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        require(h != INVALID_HANDLE_VALUE, "Cannot create collision sentinel");
        const std::unique_ptr<void, FileDeleter> sentinel(h);
        const char expected = 'x';
        DWORD done{};
        require(WriteFile(h, &expected, 1, &done, nullptr) && done == 1, "Cannot write collision sentinel");
        Playback player(api, seq, bank, {directory});
        require(count_files() == before + 1, "Spool opened before PCM production");
        pull_frames_until(player, warm);
        require(player.spool_frames() == warm && count_files() == before + 2, "Spool did not bypass occupied name");
        char observed{};
        LARGE_INTEGER zero{};
        require(SetFilePointerEx(h, zero, nullptr, FILE_BEGIN) &&
            ReadFile(h, &observed, 1, &done, nullptr) && done == 1 && observed == expected,
            "Collision altered the existing file");

        const auto stats = player.sources();
        require(player.seek(target) == target && player.seek_rebuilds() == 0, "File seek rebuilt the synth");
        const auto cross = static_cast<std::size_t>(warm - target + 123);
        std::vector<float> pcm(2 * cross);
        require(player.pull(pcm) == cross, "Short file/ring/synth join");
        for (std::size_t i = 0; i < pcm.size(); ++i)
            require(std::abs(pcm[i] - reference[2 * target + i]) < 2e-6f, "PCM differs at file/ring/synth join");
        const auto after = player.sources();
        require(after.file - stats.file == 1 && after.ring - stats.ring == 4 * sample_rate &&
            after.synth - stats.synth == 123 && after.preroll == stats.preroll && player.seek_rebuilds() == 0,
            "File/ring/synth sources not exercised");
        pull_frames_until(player, player.total() - warm - 123);
        require(player.spool_frames() == player.total(), "Tail was not committed");
        check_target(player, reference, player.total() - 35);
        check_target(player, reference, player.total());
        check_target(player, reference, 28'000);
        require(player.sources().file > after.file, "Sustained-note replay did not use the spool");
        {
            Playback other(api, seq, bank, {directory});
            pull_frames_until(other, warm);
            require(count_files() == before + 3, "Two active instances did not keep separate files");
            check_target(other, reference, target);
            require(other.sources().file >= 1, "Second instance did not read its own spool");
        }
        require(count_files() == before + 2, "Closing the second instance disturbed the first");
        check_target(player, reference, 0);
    }
    require(count_files() == before, "Normal close leaked the spool or sentinel");
    {
        struct Unwind {};
        const auto abort_playback = [&] {
            Playback player(api, seq, bank, {directory});
            pull_frames_until(player, pull_frames);
            require(count_files() == before + 1, "Unwind fixture did not open a spool");
            throw Unwind{};
        };
        try { abort_playback(); }
        catch (const Unwind&) {}
        require(count_files() == before, "Exception unwinding leaked the spool");
    }
    {
        Playback player(api, seq, bank, {directory});
        check_target(player, reference, warm); // An actual cold seek, then normal pulling beyond a gap.
        require(!player.spool_failed() && player.spool_frames() == 0 && count_files() == before,
            "A cold seek or later gap created a file without committing frame zero");
        check_target(player, reference, 0);
        require(player.spool_frames() == 258, "Starting again at frame zero did not begin the spool");
    }
    {
        constexpr std::uint64_t cap = 8'001;
        Playback player(api, seq, bank, {directory, cap * PcmSpool::frame_bytes + 3});
        pull_frames_until(player, cap - 1);
        pull_frames_until(player, pull_frames);
        require(player.spool_frames() == cap && PcmSpoolTestAccess::size(player) == cap * PcmSpool::frame_bytes,
            "Spool did not stop at the last whole frame");
        require(player.seek(warm) == warm && player.seek_rebuilds() == 0, "Initial forward seek failed");
        check_target(player, reference, warm);
        require(player.spool_frames() == cap, "Miss or subsequent pull extended a full file");
        const auto stats = player.sources();
        check_target(player, reference, cap - 1); // One file frame, then uncovered old PCM.
        const auto after = player.sources();
        require(after.file - stats.file == 1 && after.synth - stats.synth == 257 &&
            player.seek_rebuilds() == 1 && after.preroll - stats.preroll == cap,
            "Spool/uncached gap did not realign exactly");
        require(player.spool_frames() == cap && PcmSpoolTestAccess::size(player) == cap * PcmSpool::frame_bytes,
            "Rebuild changed the committed capped prefix");
    }
    {
        // A non-directory path deterministically makes the lazy open fail.
        Playback player(api, seq, bank, {samples / L"long.mid"});
        check_target(player, reference, 0);
        require(player.spool_failed() && player.spool_frames() == 0, "Open failure was not isolated");
    }
    using Fault = PcmSpoolTestAccess::Fault;
    for (auto fault : {Fault::seek, Fault::read, Fault::short_read, Fault::write, Fault::short_write}) {
        const bool writing = fault == Fault::write || fault == Fault::short_write;
        Playback player(api, seq, bank, {directory});
        pull_frames_until(player, warm);
        require(player.spool_frames() == warm, "Failure-test setup did not commit PCM");
        PcmSpoolTestAccess::inject(player, fault);
        const auto stats = player.sources();
        check_target(player, reference, writing ? warm : target);
        require(player.spool_failed() && player.spool_frames() == 0 && count_files() == before,
            "I/O failure did not disable and close the spool");
        require(player.sources().file == stats.file && player.sources().synth - stats.synth == 258 &&
            player.seek_rebuilds() == (writing ? 0u : 1u), "I/O failure lost frames or advanced twice");
        const auto calls = PcmSpoolTestAccess::calls;
        require(calls == (fault == Fault::seek ? 1u : 2u), "Failure injection was not exercised exactly once");
        check_target(player, reference, 0);
        check_target(player, reference, warm);
        require(PcmSpoolTestAccess::calls == calls && count_files() == before, "I/O retried a failed spool");
    }
    std::cout << "pcmtest: exact file/ring/synth seam, gap rebuild, sustain/tail/EOF, capacity, "
                 "collision/instance cleanup and five I/O fault paths passed\n";
}

void bench(const fs::path& file, const fs::path& bank, const FluidApi& api)
{
    const auto bytes0 = private_bytes();
    const auto start = Clock::now();
    const auto sequence = read_smf(file);
    const auto parsed_at = Clock::now();
    auto first = std::make_unique<Playback>(api, sequence, bank);
    const auto opened_at = Clock::now();
    std::array<float, 2 * pull_frames> out{};
    require(first->pull(out) > 0 && peak(out) > 1e-5f, "First bench block silent");
    const auto pcm_at = Clock::now();
    const auto bytes1 = private_bytes();
    const auto two = Clock::now();
    auto second = std::make_unique<Playback>(api, sequence, bank);
    require(second->pull(out) > 0, "Second bench instance ended early");
    const auto second_pcm_ms = elapsed(two);
    const auto bytes2 = private_bytes();
    const auto target = first->total() * 9 / 10;
    const auto cpu = process_cpu_ms();
    const auto a = Clock::now();
    first->seek(target);
    const auto far_ms = elapsed(a);
    const auto cpu_ms = process_cpu_ms() - cpu;
    const auto b = Clock::now();
    first->seek(target - sample_rate);
    const auto cache_ms = elapsed(b);
    const auto c = Clock::now();
    first->seek(sample_rate);
    const auto miss_ms = elapsed(c);
    std::cout << std::fixed << std::setprecision(3)
        << "bench: parse_ms=" << Milliseconds(parsed_at - start).count()
        << " open_ms=" << Milliseconds(opened_at - parsed_at).count()
        << " first_pull_ms=" << Milliseconds(pcm_at - opened_at).count()
        << " file_first_pcm_ms=" << Milliseconds(pcm_at - start).count()
        << " second_instance_pcm_ms=" << second_pcm_ms
        << " 90pct_forward_seek_ms=" << far_ms << " forward_seek_cpu_ms=" << cpu_ms
        << " cache_hit_ms=" << cache_ms << " back_miss_ms=" << miss_ms
        << " private_bytes=" << bytes0 << '/' << bytes1 << '/' << bytes2 << '\n';
}

void prefetch_bench(const fs::path& file, const fs::path& directory, const fs::path& bank, const FluidApi& api)
{
    const auto sequence = read_smf(file);
    const auto total = sequence.end_frame + tail_frames;
    const auto target = sequence.end_frame * 9 / 10;
    std::array<float, 2 * pull_frames> pcm{};
    {
        Playback player(api, sequence, bank);
        const auto start = Clock::now();
        player.seek(target);
        const auto n = player.pull(pcm);
        require(n > 0 && peak(std::span(pcm).first(2 * n)) > 1e-5f, "Unprepared prefetch bench was silent");
        std::cout << "unprepared: target=" << target << " seek_pull_ms=" << elapsed(start)
                  << " rebuilds=" << player.seek_rebuilds() << '\n';
    }

    const auto start = Clock::now();
    Prefetch prefetch(api, sequence, bank, {directory});
    const auto mark = [&](double fraction) {
        const auto want = static_cast<std::uint64_t>(total * fraction);
        if (fraction > 0.99) {
            require(prefetch.wait_done(std::chrono::seconds(30)), "Prefetch did not finish");
        } else {
            require(prefetch.wait_for(want, std::chrono::seconds(30)), "Prefetch did not reach the requested prefix");
        }
        return elapsed(start);
    };
    const auto ms10 = mark(0.1);
    const auto ms50 = mark(0.5);
    const auto ms90 = mark(0.9);
    const auto msDone = mark(1.0);
    if (prefetch.failed()) {
        std::cerr << "prefetch-debug: done=" << prefetch.done() << " failed=" << prefetch.failed()
                  << " spool_failed=" << prefetch.spool_failed() << " spool_error=" << prefetch.spool_error()
                  << " frames=" << prefetch.frames() << " spool_frames=" << prefetch.spool_frames()
                  << " error='" << prefetch.error() << "'\n";
    }
    require(prefetch.done() && !prefetch.failed(), "Prefetch failed: " + prefetch.error());
    require(prefetch.frames() == total, "Prefetch did not cover the whole timeline");
    std::cout << "prefetch: frames=" << prefetch.frames()
              << " bytes=" << prefetch.frames() * PcmSpool::frame_bytes
              << " ms_10=" << ms10 << " ms_50=" << ms50 << " ms_90=" << ms90
              << " ms_done=" << msDone << " truncated=" << prefetch.truncated() << '\n';

    Playback player(api, sequence, bank);
    player.attach_prefetch(&prefetch);
    for (const double fraction : {0.1, 0.5, 0.9}) {
        const auto at = static_cast<std::uint64_t>(total * fraction);
        const auto before = player.sources();
        const auto seek_start = Clock::now();
        player.seek(at);
        const auto n = player.pull(pcm);
        const auto ms = elapsed(seek_start);
        require(n > 0 && peak(std::span(pcm).first(2 * n)) > 1e-5f, "Prepared prefetch seek was silent");
        const auto after = player.sources();
        require(after.prefetch > before.prefetch && after.synth == before.synth,
            "Prepared seek did not read the prefetch PCM");
        std::cout << "prepared: target=" << at << " seek_pull_ms=" << ms
                  << " frames=" << n << " source_prefetch=" << after.prefetch - before.prefetch << '\n';
    }

    // The prefetched samples must be bit-identical to the existing exact replay.
    const auto exact_at = sequence.end_frame * 9 / 10;
    Playback reference(api, sequence, bank);
    reference.seek(exact_at);
    std::array<float, 2 * pull_frames> expected{};
    const auto expected_frames = reference.pull(expected);
    require(expected_frames > 0, "Empty exact reference");
    player.seek(exact_at);
    const auto actual_frames = player.pull(pcm);
    require(actual_frames == expected_frames, "Prepared seek length differs from exact replay");
    for (std::size_t i = 0; i < actual_frames * 2; ++i)
        require(std::abs(pcm[i] - expected[i]) < 2e-6f, "Prepared PCM differs from exact replay");
    std::cout << "exact: prepared PCM matches continuous replay at target=" << exact_at << '\n';
}

void prefetch_test(const fs::path& samples, const fs::path& directory, const fs::path& bank, const FluidApi& api)
{
    const auto sequence = read_smf(samples / L"多轨.mid");
    Render linear(api, sequence, bank);
    const auto reference = render_reference(linear);
    const auto count_files = [&] {
        return std::distance(fs::directory_iterator(directory), fs::directory_iterator());
    };
    const auto before = count_files();
    constexpr std::uint64_t total = 312'000;
    require(sequence.end_frame + tail_frames == total, "Prefetch fixture duration changed");

    {
        Prefetch prefetch(api, sequence, bank, {directory});
        require(prefetch.wait_for(total, std::chrono::seconds(10)), "Prefetch fixture did not finish");
        require(prefetch.wait_done(std::chrono::seconds(10)), "Prefetch fixture did not complete");
        if (prefetch.failed()) {
            std::cerr << "prefetch-debug: done=" << prefetch.done() << " failed=" << prefetch.failed()
                      << " spool_failed=" << prefetch.spool_failed() << " spool_error=" << prefetch.spool_error()
                      << " frames=" << prefetch.frames() << " spool_frames=" << prefetch.spool_frames()
                      << " error='" << prefetch.error() << "'\n";
        }
        require(prefetch.done() && !prefetch.failed(), "Prefetch fixture failed: " + prefetch.error());
        require(prefetch.frames() == total, "Prefetch fixture covered the wrong prefix");
        Playback player(api, sequence, bank);
        player.attach_prefetch(&prefetch);
        for (const std::uint64_t target : {0, 28'000, 124'777, 191'950, 311'999, 0}) {
            check_target(player, reference, target);
            require(player.sources().prefetch > 0, "Prefetch test did not read the prefetch spool");
        }
        {
            PcmSpoolTestAccess::inject(prefetch, PcmSpoolTestAccess::Fault::read);
            const auto before_fault = player.sources();
            check_target(player, reference, 28'000);
            const auto after_fault = player.sources();
            require(prefetch.failed(), "Prefetch read failure was not observed");
            require(after_fault.synth > before_fault.synth,
                "Prefetch read failure did not fall back to the live synth");
        }
        std::cout << "prefetch: full-prefix seeks match continuous PCM at six targets; read failure fell back\n";
    }
    require(count_files() == before, "Prefetch spool leaked after destruction");

    {
        // A bounded prefix forces a fallback seek beyond the prepared frames.
        constexpr std::uint64_t limit_frames = 5 * sample_rate;
        Prefetch prefetch(api, sequence, bank,
            {directory, limit_frames * PcmSpool::frame_bytes});
        require(prefetch.wait_for(limit_frames, std::chrono::seconds(10)), "Bounded prefetch did not fill");
        require(prefetch.wait_done(std::chrono::seconds(10)), "Bounded prefetch did not complete");
        require(prefetch.done() && prefetch.truncated() && !prefetch.failed(),
            "Bounded prefetch did not stop at its limit");
        require(prefetch.frames() == limit_frames, "Bounded prefetch wrong prefix");
        Playback player(api, sequence, bank);
        player.attach_prefetch(&prefetch);
        check_target(player, reference, 4 * sample_rate);
        require(player.sources().prefetch > 0, "Bounded prefetch did not serve a prepared target");
        const auto before_fallback = player.sources();
        check_target(player, reference, total - 2'000);
        const auto after_fallback = player.sources();
        require(after_fallback.synth > before_fallback.synth && after_fallback.prefetch == before_fallback.prefetch,
            "Unprepared target did not fall back to exact replay");
        std::cout << "prefetch: bounded prefix used exact replay beyond its prepared frames\n";
    }
    require(count_files() == before, "Bounded prefetch spool leaked after destruction");
    std::cout << "prefetch: spool cleanup passed\n";
}

void bankcheck(const fs::path& file, const FluidApi& api)
{
    const auto result = Render::check_gm(api, file);
    std::cout << "GM smoke: " << 128 - result.undetected_programs.size() << "/128 programs (key 60), "
              << 47 - result.undetected_percussion.size() << "/47 standard drum keys"
              << " (velocity " << result.velocity << ", " << result.window_ms << " ms, peak > "
              << result.min_signal << ")\n";
    if (!result.undetected_programs.empty()) {
        std::cerr << "No signal in test window (may include missing programs, zero-based):";
        for (const int program : result.undetected_programs) std::cerr << ' ' << program;
        std::cerr << '\n';
    }
    if (!result.undetected_percussion.empty()) {
        std::cerr << "No signal in test window (percussion keys):";
        for (const int key : result.undetected_percussion) std::cerr << ' ' << key;
        std::cerr << '\n';
    }
    require(result.undetected_programs.empty() && result.undetected_percussion.empty(), "SoundFont did not pass the GM smoke test");
}

#ifdef MIDI_PROTO_AUDIO
void sdl_check(bool ok) { if (!ok) throw std::runtime_error(SDL_GetError()); }

constexpr float probe_gain = 0.25f;
constexpr std::uint64_t marker_seek_frame = 175 * sample_rate; // pcm-seek.mid golden target.
constexpr std::array<std::uint64_t, 2> marker_starts{0, 700 * sample_rate / 1000};
constexpr std::size_t marker_frames_to_compare = 2048;
using MarkerPcm = std::array<std::array<float, 2 * marker_frames_to_compare>, marker_starts.size()>;

struct MixProbe {
    const std::uint64_t marker_ms;
    const bool fixed_marker;
    static constexpr unsigned marker_window_ms = 40;
    std::atomic<std::uint64_t> frames{}, first{}, last{}, marker_nonzero{}, quiet_nonzero{};
    std::atomic<unsigned> rate{}, channels{}, callbacks{};
    std::atomic<bool> bad_format{};
    std::atomic<std::int64_t> onset_ns{};
    MarkerPcm observed{};

    MixProbe(std::uint64_t late_ms, bool fixed) : marker_ms(late_ms), fixed_marker(fixed) {}

    static void SDLCALL measure(void* user, const SDL_AudioSpec* spec, float* pcm, int bytes)
    {
        auto& self = *static_cast<MixProbe*>(user);
        const auto old_rate = self.rate.load(std::memory_order_relaxed);
        const auto channels = static_cast<unsigned>(spec->channels);
        const auto rate = static_cast<unsigned>(spec->freq);
        if (spec->format != SDL_AUDIO_F32 || spec->channels <= 0 || spec->freq <= 0 || bytes < 0 ||
            (self.fixed_marker && (channels != 2 || rate != sample_rate)) ||
            (old_rate && (old_rate != rate || self.channels.load(std::memory_order_relaxed) != channels))) {
            self.bad_format.store(true, std::memory_order_relaxed);
            return;
        }
        self.rate.store(rate, std::memory_order_relaxed);
        self.channels.store(channels, std::memory_order_relaxed);
        const auto count = static_cast<unsigned>(bytes) / (sizeof(float) * channels);
        const auto start = self.frames.load(std::memory_order_relaxed);
        auto first = self.first.load(std::memory_order_relaxed);
        std::uint64_t last = 0, marker_nonzero = 0, quiet_nonzero = 0;
        const auto offset = self.marker_ms * rate / 1000;
        const auto width = marker_window_ms * std::uint64_t{rate} / 1000;
        const auto quiet_begin = 250ull * rate / 1000;
        const auto quiet_end = 650ull * rate / 1000;
        if (self.fixed_marker) {
            for (std::size_t j = 0; j < marker_starts.size(); ++j) {
                const auto begin = std::max(start, marker_starts[j]);
                const auto end = std::min(start + count, marker_starts[j] + marker_frames_to_compare);
                if (begin < end)
                    std::copy_n(pcm + 2 * (begin - start), 2 * (end - begin),
                        self.observed[j].data() + 2 * (begin - marker_starts[j]));
            }
        }
        for (std::size_t i = 0; i < count; ++i) {
            for (unsigned ch = 0; ch < channels; ++ch) {
                if (std::abs(pcm[i * channels + ch]) > 1e-5f) {
                    last = start + i + 1;
                    if (!first) {
                        first = last;
                        self.onset_ns.store(std::chrono::duration_cast<std::chrono::nanoseconds>(
                            Clock::now().time_since_epoch()).count(), std::memory_order_relaxed);
                        self.first.store(first, std::memory_order_relaxed);
                    }
                    // The fixed fixture is aligned to the requested output
                    // origin, not shifted to wherever nonzero data first appears.
                    const auto relative = self.fixed_marker ? last - 1 : last - first;
                    if (offset && relative >= offset && relative - offset < width) ++marker_nonzero;
                    if (self.fixed_marker && relative >= quiet_begin && relative < quiet_end) ++quiet_nonzero;
                    break;
                }
            }
        }
        if (last) self.last.store(last, std::memory_order_relaxed);
        if (marker_nonzero) self.marker_nonzero.fetch_add(marker_nonzero, std::memory_order_relaxed);
        if (quiet_nonzero) self.quiet_nonzero.fetch_add(quiet_nonzero, std::memory_order_relaxed);
        self.callbacks.fetch_add(1, std::memory_order_relaxed);
        self.frames.store(start + count, std::memory_order_release);
    }
};

void verify_marker_pcm(const MixProbe& mix, Render& reference, std::uint64_t target)
{
    MarkerPcm expected;
    std::array<float, 2 * pull_frames> scratch;
    for (std::size_t j = 0; j < marker_starts.size(); ++j) {
        const auto at = target + marker_starts[j];
        while (reference.position() < at) {
            const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(pull_frames, at - reference.position()));
            require(reference.pull(std::span(scratch).first(2 * n)) == n, "Short continuous marker reference");
        }
        require(reference.pull(expected[j]) == marker_frames_to_compare, "Short continuous marker reference");
    }
    const auto matches = [&](const MarkerPcm& candidate) {
        for (std::size_t j = 0; j < expected.size(); ++j)
            for (std::size_t i = 0; i < expected[j].size(); ++i)
                if (!(std::abs(expected[j][i] * probe_gain - candidate[j][i]) < 2e-6f)) return false;
        return true;
    };
    require(matches(mix.observed), "PCM target marker: wrong starting waveform");
    auto one_stale_frame = mix.observed;
    one_stale_frame[0].fill(0);
    one_stale_frame[0][0] = 0.1f;
    require(!matches(one_stale_frame), "PCM marker verifier accepted a single stale frame");
}

class AudioProbe {
    MixProbe mix_;
    SDL_AudioDeviceID device_{};
    std::unique_ptr<SDL_AudioStream, decltype(&SDL_DestroyAudioStream)> stream_{nullptr, SDL_DestroyAudioStream};
public:
    explicit AudioProbe(std::uint64_t late_ms = 0, bool fixed_marker = false) : mix_(late_ms, fixed_marker)
    {
        sdl_check(SDL_Init(SDL_INIT_AUDIO));
        const SDL_AudioSpec spec{SDL_AUDIO_F32, 2, static_cast<int>(sample_rate)};
        device_ = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec);
        try {
            sdl_check(device_ != 0);
            sdl_check(SDL_PauseAudioDevice(device_));
            sdl_check(SDL_SetAudioPostmixCallback(device_, MixProbe::measure, &mix_));
            sdl_check(SDL_SetAudioDeviceGain(device_, probe_gain));
        } catch (...) {
            if (device_) SDL_CloseAudioDevice(device_);
            SDL_Quit();
            throw;
        }
    }
    ~AudioProbe()
    {
        SDL_CloseAudioDevice(device_);
        stream_.reset();
        SDL_Quit();
    }
    void bind(const SDL_AudioSpec& source)
    {
        stream_.reset(SDL_CreateAudioStream(&source, nullptr));
        sdl_check(stream_ != nullptr);
        sdl_check(SDL_BindAudioStream(device_, stream_.get()));
    }
    void put(const void* input, int bytes) { sdl_check(SDL_PutAudioStreamData(stream_.get(), input, bytes)); }
    void resume() { sdl_check(SDL_ResumeAudioDevice(device_)); }
    int queued() const
    {
        const int bytes = SDL_GetAudioStreamQueued(stream_.get());
        sdl_check(bytes >= 0);
        return bytes;
    }
    void finish(Clock::time_point start, double expected_ms, const std::function<void(const MixProbe&)>& verify = {})
    {
        sdl_check(SDL_FlushAudioStream(stream_.get()));
        const auto wait = Clock::now();
        while (queued() != 0 || mix_.frames.load(std::memory_order_acquire) * 1000.0 <
                expected_ms * mix_.rate.load(std::memory_order_relaxed) || mix_.callbacks.load() < 2) {
            require(!mix_.bad_format.load(), "SDL postmix format changed during the measurement");
            require(elapsed(wait) < expected_ms + 2000, "Audio output did not drain");
            SDL_Delay(2);
        }
        sdl_check(SDL_PauseAudioDevice(device_));
        require(!mix_.bad_format.load(), "SDL postmix format changed during the measurement");
        const auto first = mix_.first.load();
        const auto rate = mix_.rate.load();
        require(first != 0 && rate != 0, "Audio output was silent");
        const auto span = (mix_.last.load() - first) * 1000.0 / rate;
        const auto marker_frames = MixProbe::marker_window_ms * std::uint64_t{rate} / 1000;
        const auto marker_nonzero = mix_.marker_nonzero.load();
        if (mix_.fixed_marker) {
            require((first - 1) * 1000 < 40ull * rate, "PCM target marker: first burst arrived late");
            require(mix_.quiet_nonzero.load() == 0, "PCM target marker: stale PCM in the expected gap");
        }
        require(!mix_.marker_ms || (marker_frames && marker_nonzero * 4 >= marker_frames),
            mix_.fixed_marker ? "PCM target marker: missing second burst" : "SDL postmix did not receive the late note/tail marker");
        const auto onset_time = Milliseconds(std::chrono::nanoseconds(mix_.onset_ns.load()) - start.time_since_epoch()).count();
        if (verify) verify(mix_);
        std::cout << "postmix: driver=" << SDL_GetCurrentAudioDriver() << " device_hz=" << rate
                  << " first_postmix_ms=" << onset_time << " nonzero_span_ms=" << span;
        if (mix_.marker_ms) std::cout << " marker_nonzero_frames=" << marker_nonzero << '/' << marker_frames;
        std::cout << '\n';
    }
};

void wav(const fs::path& file)
{
    AudioProbe audio;
    SDL_AudioSpec source{};
    Uint8* bytes = nullptr;
    Uint32 size = 0;
    const auto start = Clock::now();
    sdl_check(SDL_LoadWAV(utf8(file).c_str(), &source, &bytes, &size));
    const std::unique_ptr<Uint8, decltype(&SDL_free)> pcm(bytes, SDL_free);
    require(size <= static_cast<Uint32>(std::numeric_limits<int>::max()), "WAV too large for prototype");
    const auto ms = size * 1000.0 / (SDL_AUDIO_FRAMESIZE(source) * source.freq);
    audio.bind(source);
    audio.put(pcm.get(), static_cast<int>(size));
    audio.resume();
    audio.finish(start, ms);
}

void play(const fs::path& file, const fs::path& bank, std::uint64_t target, std::uint64_t late_ms,
    PcmSpool::Options spool = {}, std::wstring_view scenario = {})
{
    const bool controlled = !scenario.empty();
    AudioProbe audio(late_ms, controlled);
    audio.bind(SDL_AudioSpec{SDL_AUDIO_F32, 2, static_cast<int>(sample_rate)});
    auto start = Clock::now();
    const auto& api = FluidApi::instance();
    const auto sequence = read_smf(file);
    Playback player(api, sequence, bank, std::move(spool));
    constexpr auto startup_frames = 3 * pull_frames;
    double prepare_ms = 0;
    std::uint64_t prepared_frames = 0;
    if (scenario == L"hit") {
        prepared_frames = target + 4 * sample_rate + startup_frames;
        require(prepared_frames <= player.total() && prepared_frames <= PcmSpool::max_bytes / PcmSpool::frame_bytes,
            "Hit probe needs a target and room for four ring seconds plus three startup blocks after it");
        const auto prepare = Clock::now();
        pull_frames_until(player, prepared_frames);
        prepare_ms = elapsed(prepare);
        require(player.spool_frames() == prepared_frames, "Cache prefill failed");
    }
    const auto before = player.sources();
    if (target) start = Clock::now(); // measure a seek on an already constructed decoder
    const auto actual_start = player.seek(target);
    require(actual_start < player.total(), "Seek is at end; nothing to audition");
    std::array<float, 2 * pull_frames> out{};
    bool started = false;
    std::uint64_t queued_frames = 0;
    Playback::Sources startup;
    for (auto n = player.pull(out); n; n = player.pull(out)) {
        const auto deadline = Clock::now();
        while (audio.queued() > 16 * static_cast<int>(sizeof(out))) {
            require(elapsed(deadline) < 2000, "Audio device stopped consuming PCM");
            SDL_Delay(2);
        }
        audio.put(out.data(), static_cast<int>(n * 2 * sizeof(float)));
        if (!started) queued_frames += n;
        if (!started && queued_frames >= startup_frames) {
            startup = player.sources();
            require(scenario != L"first" || player.spool_frames() == queued_frames,
                "Cache-on first play did not commit the startup PCM");
            audio.resume();
            started = true;
        }
    }
    if (!started) audio.resume();
    if (controlled) {
        require(started && queued_frames == startup_frames && !player.spool_failed(), "Controlled PCM startup failed");
        const auto file_start = startup.file - before.file;
        const auto ring_start = startup.ring - before.ring;
        const auto synth_start = startup.synth - before.synth;
        const auto preroll = startup.preroll - before.preroll;
        require(ring_start == 0 && (scenario == L"hit"
            ? file_start == queued_frames && synth_start == 0 && preroll == 0
            : file_start == 0 && synth_start == queued_frames && preroll == target),
            "Startup PCM did not come from the expected source");
        std::cout << "pcm_start: file=" << file_start << " ring=" << ring_start << " synth=" << synth_start
                  << " preroll=" << preroll << " prepared_bytes=" << prepared_frames * PcmSpool::frame_bytes
                  << " prepare_ms=" << prepare_ms << " final_bytes=" << player.spool_frames() * PcmSpool::frame_bytes << '\n';
    }
    const auto expected_ms = (player.total() - actual_start) * 1000.0 / sample_rate;
    if (controlled) {
        // Re-render the known fixture target after measurement; neither this
        // reference nor the hit prefill contributes to the reported latency.
        audio.finish(start, expected_ms, [&](const MixProbe& mix) {
            Render reference(api, sequence, bank);
            verify_marker_pcm(mix, reference, target ? marker_seek_frame : 0);
        });
    } else {
        audio.finish(start, expected_ms);
    }
}
#endif
} // namespace

int wmain(int argc, wchar_t* argv[])
{
    try {
        if (argc == 1) {
            std::cout << "midi-probe selftest <fixtures> [bank] | bench <long.mid> [bank] | bankcheck <bank>\n"
                         "           verified-render <short.mid> [user.sf2]\n"
                         "           verified-render-small <short.mid> [user.sf2]\n"
                         "           pcmtest <fixtures> <spool-dir> [bank]\n"
                         "           prefetch-test <fixtures> <spool-dir> [bank]\n"
                         "           prefetch-bench <long.mid> <spool-dir> [bank]\n"
                         "           play <file.mid> [seek-ms [marker-start-ms [bank]]] | wav <file.wav> | parse <file.mid>\n"
                         "           play-cache <file.mid> <spool-dir> <base|first|hit|miss> [seek-ms [bank]]\n";
            return 0;
        }
        const std::wstring_view mode(argv[1]);
        require(argc >= 3, "Missing input path");
        const fs::path file(argv[2]);
        const auto bank = exe_dir() / L"midi-runtime" / MIDI_PROTO_BANK;
        if (mode == L"parse") {
            const auto seq = read_smf(file);
            std::cout << "end_frame=" << seq.end_frame << " events=" << seq.events.size() << '\n';
            return 0;
        }
        if (mode == L"verified-render" || mode == L"verified-render-small") {
            const bool small = mode == L"verified-render-small";
            require(argc <= 4, small ? "Expected verified-render-small <short.mid> [user.sf2]" :
                "Expected verified-render <short.mid> [user.sf2]");
            const auto approved = bank.parent_path() / (small ? L"gervill.sf2" : L"default.sf3");
            verified_render(file, approved, small ? BankSource::prototype_gervill : BankSource::shipped_sf3,
                argc == 4 ? std::optional<fs::path>(argv[3]) : std::nullopt);
            return 0;
        }
        if (mode == L"bankcheck") {
            require(argc == 3, "Expected bankcheck <bank>");
            bankcheck(file, FluidApi::instance());
            return 0;
        }
        if (mode == L"pcmtest") {
            require(argc == 4 || argc == 5, "Expected pcmtest <fixtures> <spool-dir> [bank]");
            pcmtest(file, argv[3], argc == 5 ? fs::path(argv[4]) : bank, FluidApi::instance());
            return 0;
        }
        if (mode == L"prefetch-test") {
            require(argc == 4 || argc == 5, "Expected prefetch-test <fixtures> <spool-dir> [bank]");
            prefetch_test(file, argv[3], argc == 5 ? fs::path(argv[4]) : bank, FluidApi::instance());
            return 0;
        }
        if (mode == L"prefetch-bench") {
            require(argc == 4 || argc == 5, "Expected prefetch-bench <long.mid> <spool-dir> [bank]");
            prefetch_bench(file, argv[3], argc == 5 ? fs::path(argv[4]) : bank, FluidApi::instance());
            return 0;
        }
#ifdef MIDI_PROTO_AUDIO
        if (mode == L"wav") { wav(file); return 0; } // Deliberately never loads FluidSynth.
        if (mode == L"play") {
            require(argc <= 6, "Expected play <file.mid> [seek-ms [marker-start-ms [bank]]]");
            const auto target = argc > 3 ? pcm_position(argv[3]) : 0;
            const auto late = argc > 4 ? pcm_position(argv[4]) * 1000 / sample_rate : 0;
            play(file, argc > 5 ? fs::path(argv[5]) : bank, target, late);
            return 0;
        }
        if (mode == L"play-cache") {
            require(argc >= 5 && argc <= 7, "Expected play-cache <file.mid> <spool-dir> <base|first|hit|miss> [seek-ms [bank]]");
            const std::wstring_view scenario(argv[4]);
            const auto target = argc > 5 ? pcm_position(argv[5]) : 0;
            require(scenario == L"base" || (scenario == L"first" && target == 0) ||
                ((scenario == L"hit" || scenario == L"miss") && target > 0), "Invalid cache probe scenario/target");
            require(scenario == L"base" || argv[3][0], "Cache probe requires a nonempty spool directory");
            constexpr auto second_burst_ms = 720;
            play(file, argc > 6 ? fs::path(argv[6]) : bank, target, second_burst_ms,
                {scenario == L"base" ? fs::path{} : fs::path(argv[3])}, scenario);
            return 0;
        }
#endif
        if (mode == L"selftest" || mode == L"bench") {
            require(argc <= 4, "Expected selftest/bench <input> [bank]");
            const auto& api = FluidApi::instance();
            const auto selected = argc > 3 ? fs::path(argv[3]) : bank;
            if (mode == L"selftest") selftest(file, selected, api);
            else bench(file, selected, api);
            return 0;
        }
        throw std::runtime_error("Unknown or disabled probe command");
    } catch (const std::exception& error) {
        std::cerr << "midi-probe: ";
        if (argc > 1 && std::wstring_view(argv[1]) == L"verified-render-small")
            std::cerr << "verified-render-small: ";
        std::cerr << error.what() << '\n';
        return 1;
    }
}
