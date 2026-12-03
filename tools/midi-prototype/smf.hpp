#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <queue>
#include <span>
#include <stdexcept>
#include <vector>

namespace midi_proto {

constexpr std::uint64_t sample_rate = 48000;

enum class ErrorKind { malformed, unsupported, limit };

struct SmfError : std::runtime_error {
    ErrorKind kind;

    SmfError(ErrorKind kind_, const char* message) : std::runtime_error(message), kind(kind_) {}
};

struct Event {
    std::uint64_t frame{};
    std::uint8_t status{}, a{}, b{};
};

struct Sequence {
    std::vector<Event> events;
    std::uint64_t end_frame{};
};

namespace smf_detail {

constexpr std::size_t max_bytes = 32u * 1024u * 1024u;
constexpr std::size_t max_tracks = 128;
constexpr std::size_t max_events = 1'000'000; // Counts skipped events and EOT too.
constexpr std::uint64_t max_frames = 4 * 60 * 60 * sample_rate;
constexpr std::uint32_t mthd = 0x4d546864; // MThd
constexpr std::uint32_t mtrk = 0x4d54726b; // MTrk

struct Reader {
    std::span<const std::uint8_t> remaining;

    bool empty() const { return remaining.empty(); }

    std::span<const std::uint8_t> take(std::size_t count) {
        if (count > remaining.size()) {
            throw SmfError(ErrorKind::malformed, "Truncated SMF chunk or event");
        }
        const auto prefix = remaining.first(count);
        remaining = remaining.subspan(count);
        return prefix;
    }

    std::uint8_t byte() { return take(1).front(); }

    std::uint8_t data() {
        const auto value = byte();
        if (value >= 0x80) {
            throw SmfError(ErrorKind::malformed, "Invalid SMF channel data byte");
        }
        return value;
    }

    std::uint32_t big_endian(std::size_t count) {
        std::uint32_t value = 0;
        for (const auto b : take(count)) {
            value = (value << 8) | b;
        }
        return value;
    }

    std::uint32_t vlq() {
        std::uint32_t value = 0;
        for (int i = 0; i < 4; ++i) {
            const auto b = byte();
            value = (value << 7) | (b & 0x7fu);
            if (b < 0x80) {
                return value;
            }
        }
        throw SmfError(ErrorKind::malformed, "SMF variable-length quantity exceeds four bytes");
    }
};

struct Track {
    Reader input{};
    std::uint64_t tick{};
    std::uint8_t running_status{};
};

struct Pending {
    std::uint64_t tick;
    std::size_t track;
    std::uint8_t status, a = 0, b = 0;
    std::uint32_t tempo = 0; // status 0xff: positive tempo, or zero for EOT.
};

struct Later {
    bool operator()(const Pending& lhs, const Pending& rhs) const {
        return lhs.tick == rhs.tick ? lhs.track > rhs.track : lhs.tick > rhs.tick;
    }
};

inline Pending advance(Track& track, std::size_t index, std::size_t& event_count) {
    auto& in = track.input;
    while (!in.empty()) {
        if (event_count == max_events) {
            throw SmfError(ErrorKind::limit, "SMF exceeds the 1,000,000 event limit");
        }
        ++event_count;
        // At most max_events deltas, each <= 0x0fff'ffff, fit in uint64_t.
        track.tick += in.vlq();
        const auto first = in.byte();
        const auto status = first < 0x80 ? track.running_status : first;
        if (status >= 0x80 && status <= 0xef) {
            track.running_status = status;
            const auto a = first < 0x80 ? first : in.data();
            const auto family = status & 0xf0;
            const auto b = (family == 0xc0 || family == 0xd0) ? std::uint8_t{0} : in.data();
            return {track.tick, index, status, a, b};
        }

        // SMF running status is local to a track and cancelled by Meta and SysEx.
        track.running_status = 0;
        if (status == 0xf0 || status == 0xf7) {
            // Skip length-delimited packets (including escapes) without copying.
            // GM System On/reset and vendor settings are not dispatched: playback
            // starts from the synth's defaults and won't reproduce in-song resets.
            in.take(in.vlq());
        } else if (status == 0xff) {
            const auto type = in.data();
            const auto payload = in.take(in.vlq());
            if (type == 0x2f) {
                if (!payload.empty() || !in.empty()) {
                    throw SmfError(ErrorKind::malformed, "SMF End of Track must be empty and last");
                }
                return {track.tick, index, status};
            }
            if (type == 0x51) {
                // RP-001: recognize the required prefix and ignore future extra data.
                Reader tempo_bytes{payload};
                const auto tempo = tempo_bytes.big_endian(3);
                if (tempo == 0) {
                    throw SmfError(ErrorKind::malformed, "SMF tempo must be positive");
                }
                return {track.tick, index, status, 0, 0, tempo};
            }
        } else {
            throw SmfError(ErrorKind::malformed, "Invalid SMF status or missing running status");
        }
    }
    throw SmfError(ErrorKind::malformed, "SMF track is missing End of Track");
}

} // namespace smf_detail

inline Sequence parse_smf(std::span<const std::uint8_t> bytes) {
    using namespace smf_detail;
    if (bytes.size() > max_bytes) {
        throw SmfError(ErrorKind::limit, "SMF exceeds the 32 MiB file size limit");
    }
    Reader input{bytes};
    const auto tag = input.big_endian(4);
    if (tag != mthd) {
        if (tag == 0x52494646 && bytes.size() >= 12) { // RIFF
            input.take(4); // RIFF length is little endian; not needed for recognition.
            if (input.big_endian(4) == 0x524d4944) { // RMID
                throw SmfError(ErrorKind::unsupported, "RIFF RMID is unsupported");
            }
        }
        throw SmfError(ErrorKind::malformed, "Missing SMF MThd header");
    }
    Reader header{input.take(input.big_endian(4))};
    const auto format = header.big_endian(2);
    const auto track_count = header.big_endian(2);
    const auto division = header.big_endian(2);
    if (format > 1) {
        throw SmfError(ErrorKind::unsupported, "Only SMF formats 0 and 1 are supported");
    }
    if (track_count > max_tracks) {
        throw SmfError(ErrorKind::limit, "SMF exceeds the 128 track limit");
    }
    if (track_count == 0 || (format == 0 && track_count != 1)) {
        throw SmfError(ErrorKind::malformed, "Invalid SMF track count for this format");
    }
    if ((division & 0x8000) != 0) {
        throw SmfError(ErrorKind::unsupported, "SMF SMPTE time division is unsupported");
    }
    if (division == 0) {
        throw SmfError(ErrorKind::malformed, "SMF PPQN must be positive");
    }

    std::array<Track, max_tracks> tracks{};
    std::size_t loaded = 0;
    while (!input.empty()) {
        const auto id = input.big_endian(4);
        const auto chunk = input.take(input.big_endian(4));
        if (id == mtrk) {
            if (loaded == max_tracks) {
                throw SmfError(ErrorKind::limit, "SMF exceeds the 128 track limit");
            }
            if (loaded == track_count) {
                throw SmfError(ErrorKind::malformed, "SMF has more tracks than declared");
            }
            tracks[loaded++].input = Reader{chunk};
        } else if (id == mthd) {
            throw SmfError(ErrorKind::malformed, "Duplicate SMF MThd header");
        }
        // Other chunk IDs are allowed by RP-001; their lengths are still checked.
    }
    if (loaded != track_count) {
        throw SmfError(ErrorKind::malformed, "SMF has fewer tracks than declared");
    }

    // One lookahead per track: the heap orders by tick and track index. Each
    // track supplies its next event only after the current one is consumed.
    std::priority_queue<Pending, std::vector<Pending>, Later> pending;
    std::size_t event_count = 0;
    for (std::size_t i = 0; i < loaded; ++i) {
        pending.push(advance(tracks[i], i, event_count));
    }

    Sequence sequence;
    std::uint64_t tick = 0;
    std::uint32_t tempo = 500'000;
    // At 48 kHz, frames = sum(delta_ticks * us_per_quarter * 6) / (PPQN * 125).
    // Keep the unrounded numerator across tempo changes. Check against the exact
    // duration budget before multiplying, so even oversized deltas cannot overflow.
    static_assert(sample_rate * 125 == 1'000'000 * 6);
    static_assert(max_frames < (std::numeric_limits<std::uint64_t>::max)() / (0x7fff * 125));
    const std::uint64_t denominator = std::uint64_t{division} * 125;
    const auto budget = max_frames * denominator;
    std::uint64_t numerator = 0;
    while (!pending.empty()) {
        const auto event = pending.top();
        pending.pop();
        const auto delta = event.tick - tick;
        const auto scale = std::uint64_t{tempo} * 6;
        if (delta > (budget - numerator) / scale) {
            throw SmfError(ErrorKind::limit, "SMF sequence duration exceeds four hours");
        }
        numerator += delta * scale;
        tick = event.tick;
        const auto frame = (numerator + denominator / 2) / denominator; // Nearest; ties up.
        if (event.status != 0xff) {
            sequence.events.push_back({frame, event.status, event.a, event.b});
        } else if (event.tempo != 0) {
            // Format 1 should keep tempo in track 0; accept off-track tempo in
            // the same deterministic order. A change affects only later ticks.
            tempo = event.tempo;
        } else {
            // Latest EOT wins, even if the last stretch contains only silence.
            sequence.end_frame = frame;
            continue;
        }
        pending.push(advance(tracks[event.track], event.track, event_count));
    }
    return sequence;
}

inline Sequence read_smf(const std::filesystem::path& file) {
    std::ifstream input(file, std::ios::binary | std::ios::ate);
    const std::streamoff size = input.tellg();
    if (size < 0) {
        throw SmfError(ErrorKind::malformed, "Cannot open or size SMF file");
    }
    if (size > static_cast<std::streamoff>(smf_detail::max_bytes)) {
        throw SmfError(ErrorKind::limit, "SMF exceeds the 32 MiB file size limit");
    }
    if (!input.seekg(0)) {
        throw SmfError(ErrorKind::malformed, "Cannot seek in SMF file");
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
    if (!bytes.empty() && !input.read(reinterpret_cast<char*>(bytes.data()),
                                      static_cast<std::streamsize>(size))) {
        throw SmfError(ErrorKind::malformed, "Cannot read complete SMF file");
    }
    if (input.peek() != std::char_traits<char>::eof() || input.bad()) {
        throw SmfError(ErrorKind::malformed, "SMF file changed or could not be read");
    }
    return parse_smf(bytes);
}

} // namespace midi_proto
