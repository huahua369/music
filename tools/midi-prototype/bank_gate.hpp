#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string_view>

namespace midi_proto {

struct BankRejected : std::runtime_error {
    using std::runtime_error::runtime_error;
};

namespace bank_gate {

using Bytes = std::span<const std::uint8_t>;

struct Range { std::size_t start{}, count{}; };
struct SamplePool { Range samples, low_bytes; };

inline std::uint16_t le16(Bytes b)
{
    return static_cast<std::uint16_t>(b[0] | (static_cast<unsigned>(b[1]) << 8));
}

inline std::uint32_t le32(Bytes b)
{
    return le16(b) | (static_cast<std::uint32_t>(le16(b.subspan(2))) << 16);
}

struct Reader {
    Bytes remaining;

    Bytes take(std::size_t n)
    {
        if (n > remaining.size()) throw BankRejected("SoundFont chunk exceeds its parent");
        const auto first = remaining.first(n);
        remaining = remaining.subspan(n);
        return first;
    }

    std::string_view tag()
    {
        return {reinterpret_cast<const char*>(take(4).data()), 4};
    }

    struct Chunk { std::string_view id; Bytes data; };

    Chunk chunk()
    {
        const auto id = tag();
        const auto n = le32(take(4));
        // SoundFont's sizes include its 16-bit alignment (including sm24).
        if (n % 2) throw BankRejected("Invalid odd SoundFont chunk size");
        return {id, take(n)};
    }

    Bytes expect(std::string_view id)
    {
        const auto c = chunk();
        if (c.id != id) throw BankRejected("Missing or misplaced SoundFont chunk");
        return c.data;
    }

    Bytes list(std::string_view kind)
    {
        Reader list{expect("LIST")};
        if (list.tag() != kind) throw BankRejected("Unexpected SoundFont LIST type");
        return list.remaining;
    }
};

inline Reader soundfont(Bytes bytes)
{
    Reader file{bytes};
    Reader riff{file.expect("RIFF")};
    if (!file.remaining.empty() || riff.tag() != "sfbk")
        throw BankRejected("Not a complete RIFF sfbk");
    return riff;
}

inline Range region(Bytes whole, Bytes part)
{
    return {static_cast<std::size_t>(part.data() - whole.data()), part.size()};
}

inline unsigned pcm_version(Bytes info)
{
    constexpr std::array<std::string_view, 9> ids{
        "ifil", "isng", "INAM", "ICRD", "IENG", "IPRD", "ICOP", "ICMT", "ISFT"};
    std::array<bool, ids.size()> seen{};
    unsigned minor = 0;
    Reader r{info};
    while (!r.remaining.empty()) {
        const auto [id, data] = r.chunk();
        std::size_t i = 0;
        while (i < ids.size() && ids[i] != id) ++i;
        if (i == 0) {
            if (data.size() != 4 || le16(data) != 2)
                throw BankRejected("User bank must be PCM SF2 (major version 2)");
            minor = le16(data.subspan(2));
            if (minor != 0 && minor != 1 && minor != 4)
                throw BankRejected("Unsupported PCM SF2 version");
        } else if (i == ids.size()) {
            throw BankRejected("Non-PCM or nonstandard SoundFont INFO field");
        } else if (data.empty() || data.size() > (id == "ICMT" ? 65536u : 256u) || data.back() != 0) {
            throw BankRejected("Invalid SoundFont INFO text");
        }
        if (seen[i]) throw BankRejected("Duplicate SoundFont INFO field");
        seen[i] = true;
    }
    if (!seen[0] || !seen[1] || !seen[2]) throw BankRejected("Required SoundFont INFO is missing");
    return minor;
}

inline void check_indices(Bytes table, std::size_t stride, std::size_t field, std::size_t limit)
{
    unsigned prev = 0;
    for (std::size_t i = field; i < table.size(); i += stride) {
        const auto index = le16(table.subspan(i));
        if (index < prev || index > limit || (i == field && index != 0))
            throw BankRejected("SoundFont table reference out of range or order");
        prev = index;
    }
    if (prev != limit) throw BankRejected("SoundFont terminal table reference mismatch");
}

inline SamplePool inspect_pcm(Bytes bytes)
{
    auto riff = soundfont(bytes);
    const auto version = pcm_version(riff.list("INFO"));
    Reader sdta{riff.list("sdta")};
    const auto smpl = sdta.expect("smpl");
    if (smpl.empty()) throw BankRejected("Empty SoundFont PCM pool");
    const auto points = smpl.size() / 2;
    SamplePool pool{region(bytes, smpl), {}};
    if (!sdta.remaining.empty()) {
        const auto sm24 = sdta.expect("sm24");
        if (version != 4 || sm24.size() != points + points % 2 || !sdta.remaining.empty())
            throw BankRejected("Invalid SoundFont 24-bit PCM pool");
        pool.low_bytes = region(bytes, sm24.first(points)); // Exclude alignment byte.
    }

    Reader pdta{riff.list("pdta")};
    constexpr std::array<std::string_view, 9> names{
        "phdr", "pbag", "pmod", "pgen", "inst", "ibag", "imod", "igen", "shdr"};
    constexpr std::array<std::size_t, names.size()> strides{38, 4, 10, 4, 22, 4, 10, 4, 46};
    enum : std::size_t { phdr, pbag, pmod, pgen, inst, ibag, imod, igen, shdr };
    std::array<Bytes, names.size()> tables{};
    std::array<std::size_t, names.size()> records{};
    for (std::size_t i = 0; i < names.size(); ++i) {
        tables[i] = pdta.expect(names[i]);
        records[i] = tables[i].size() / strides[i];
        if (tables[i].size() % strides[i] || !records[i] || records[i] > 65'536)
            throw BankRejected("Invalid SoundFont table size");
    }
    if (!pdta.remaining.empty() || !riff.remaining.empty() || records[phdr] < 2 ||
        records[inst] < 2 || records[shdr] < 2)
        throw BankRejected("Incomplete or extra SoundFont data");
    check_indices(tables[phdr], strides[phdr], 24, records[pbag] - 1);
    check_indices(tables[inst], strides[inst], 20, records[ibag] - 1);
    check_indices(tables[pbag], strides[pbag], 0, records[pgen] - 1);
    check_indices(tables[pbag], strides[pbag], 2, records[pmod] - 1);
    check_indices(tables[ibag], strides[ibag], 0, records[igen] - 1);
    check_indices(tables[ibag], strides[ibag], 2, records[imod] - 1);
    const auto check_generator_refs = [&](std::size_t table, unsigned op, std::size_t ref) {
        for (std::size_t i = 0; i + 1 < records[table]; ++i) {
            const auto row = tables[table].subspan(i * strides[table]);
            if (le16(row) == op && le16(row.subspan(2)) >= records[ref] - 1)
                throw BankRejected("SoundFont generator refers to a missing record");
        }
    };
    check_generator_refs(pgen, 41, inst); // instrument
    check_generator_refs(igen, 53, shdr); // sampleID

    const auto sample = [&](std::size_t i) { return tables[shdr].subspan(i * strides[shdr], strides[shdr]); };
    const auto count = records[shdr] - 1; // Last record is the terminator, not a sample.
    for (std::size_t i = 0; i < count; ++i) {
        const auto row = sample(i);
        const auto start = le32(row.subspan(20)), end = le32(row.subspan(24));
        const auto loop_start = le32(row.subspan(28)), loop_end = le32(row.subspan(32));
        const auto type = le16(row.subspan(44)); // Exact allow-list, not a masked test.
        if (type != 1 && type != 2 && type != 4)
            throw BankRejected("Only mono or stereo RAM PCM samples are allowed");
        if (start > loop_start || loop_start >= loop_end || loop_end > end || end > points ||
            !le32(row.subspan(36)))
            throw BankRejected("SoundFont PCM sample or loop is out of bounds");
        if (type != 1) {
            const auto link = le16(row.subspan(42));
            if (link >= count || le16(sample(link).subspan(44)) != (type == 2 ? 4 : 2) ||
                le16(sample(link).subspan(42)) != i)
                throw BankRejected("SoundFont stereo samples are not paired");
        }
    }
    return pool;
}

} // namespace bank_gate
} // namespace midi_proto
