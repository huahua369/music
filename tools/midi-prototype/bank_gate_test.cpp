#include "synth.hpp"

#include <iostream>
#include <limits>

namespace midi_proto {
struct BankSnapshotTestAccess {
    static auto inspect(bank_gate::Bytes bytes, BankSource source)
    {
        // Test the actual post-authentication dispatch without changing a pinned hash.
        return BankSnapshot::inspect(bytes, source);
    }
};
}

namespace {
using namespace midi_proto;
using Buffer = std::vector<std::uint8_t>;

void check(bool okay, const char* what)
{
    if (!okay) throw std::runtime_error(what);
}

void put16(Buffer& at, std::size_t index, unsigned value)
{
    at.at(index) = static_cast<std::uint8_t>(value);
    at.at(index + 1) = static_cast<std::uint8_t>(value >> 8);
}

void put32(Buffer& at, std::size_t index, std::uint32_t value)
{
    put16(at, index, value & 0xffffu);
    put16(at, index + 2, value >> 16);
}

void append(Buffer& buffer, std::string_view id, const Buffer& body)
{
    buffer.insert(buffer.end(), id.begin(), id.end());
    const auto start = buffer.size();
    buffer.resize(start + 4);
    put32(buffer, start, static_cast<std::uint32_t>(body.size()));
    buffer.insert(buffer.end(), body.begin(), body.end());
}

// Small structural specimens, solely for the host validator; never handed to FluidSynth.
Buffer pcm_specimen(unsigned points, bool stereo, unsigned extra_low_bytes = 0)
{
    Buffer info{'I', 'N', 'F', 'O'};
    append(info, "ifil", {2, 0, 4, 0});
    append(info, "isng", {'t', 0});
    append(info, "INAM", {'t', 0});
    Buffer sdta{'s', 'd', 't', 'a'};
    append(sdta, "smpl", Buffer(2 * points));
    append(sdta, "sm24", Buffer(points + points % 2 + extra_low_bytes));
    Buffer pdta{'p', 'd', 't', 'a'};
    Buffer phdr(76), bag(8), inst(44), pgen(8), igen(8);
    put16(phdr, 38 + 24, 1);
    put16(bag, 4, 1);
    put16(inst, 22 + 20, 1);
    put16(pgen, 0, 41);
    put16(igen, 0, 53);
    append(pdta, "phdr", phdr);
    append(pdta, "pbag", bag);
    append(pdta, "pmod", Buffer(10));
    append(pdta, "pgen", pgen);
    append(pdta, "inst", inst);
    append(pdta, "ibag", bag);
    append(pdta, "imod", Buffer(10));
    append(pdta, "igen", igen);
    Buffer shdr(stereo ? 138 : 92);
    for (std::size_t r = 0; r < (stereo ? 2u : 1u); ++r) {
        const auto at = r * 46;
        put32(shdr, at + 24, 96);
        put32(shdr, at + 28, 16);
        put32(shdr, at + 32, 64);
        put32(shdr, at + 36, 48000);
        put16(shdr, at + 42, r == 0 && stereo ? 1 : 0);
        put16(shdr, at + 44, stereo ? (r == 0 ? 2 : 4) : 1);
    }
    append(pdta, "shdr", shdr);
    Buffer riff{'s', 'f', 'b', 'k'}, file;
    for (const auto* group : {&info, &sdta, &pdta}) append(riff, "LIST", *group);
    append(file, "RIFF", riff);
    return file;
}

std::size_t payload(const Buffer& b, std::string_view tag)
{
    const auto found = std::search(b.begin(), b.end(), tag.begin(), tag.end());
    if (found == b.end()) throw std::runtime_error("Missing test chunk");
    return static_cast<std::size_t>(found - b.begin()) + 8;
}

void reject(const Buffer& b, std::string_view reason)
{
    try {
        (void)bank_gate::inspect_pcm(b);
    } catch (const BankRejected& error) {
        check(std::string_view(error.what()).contains(reason), "Unexpected reason from SF2 gate");
        return;
    }
    throw std::runtime_error("Rejected test case passed the SF2 gate");
}

void check_policy()
{
    for (const unsigned points : {160u, 161u}) {
        auto a = pcm_specimen(points, true);
        const auto pool = bank_gate::inspect_pcm(a);
        check(pool.samples.count == 2 * points && pool.low_bytes.count == points,
            "24-bit PCM must account for samples without the alignment byte");
        put16(a, payload(a, "ifil") + 2, 1);
        reject(a, "24-bit PCM pool");
    }
    auto b = pcm_specimen(160, true);
    put16(b, payload(b, "shdr") + 42, 0);
    reject(b, "not paired");
    b = pcm_specimen(161, false);
    put16(b, payload(b, "shdr") + 44, 0); // not a recognized PCM sample type
    reject(b, "RAM PCM");
    check(BankSnapshotTestAccess::inspect(b, BankSource::shipped_sf3).samples.count == 322,
        "SF3 witness control did not observe the sample chunk");
    try {
        (void)BankSnapshotTestAccess::inspect(b, BankSource::prototype_gervill);
        throw std::runtime_error("Gervill skipped PCM validation after authentication");
    } catch (const BankRejected& error) {
        check(std::string_view(error.what()).contains("RAM PCM"), "Unexpected Gervill PCM gate rejection");
    }
    b = pcm_specimen(160, false);
    put32(b, payload(b, "shdr") + 24, 161);
    reject(b, "sample or loop");
    b = pcm_specimen(160, false);
    put16(b, payload(b, "igen") + 2, 1); // points at the sentinel rather than the actual sample
    reject(b, "missing record");
    b = pcm_specimen(160, false);
    put16(b, payload(b, "ifil"), 3);
    reject(b, "major version 2");
    b = pcm_specimen(160, false);
    b.pop_back();
    reject(b, "chunk exceeds");
    b = pcm_specimen(161, false);
    put32(b, payload(b, "sm24") - 4, 161);
    reject(b, "odd SoundFont chunk");
    reject(pcm_specimen(161, false, 2), "24-bit PCM pool"); // Even, but not the correct size.
}

void check_callbacks(const std::filesystem::path& known_sf2)
{
    const BankSnapshot bank(known_sf2, BankSource::user_pcm_sf2);
    std::string token;
    {
        BankReadScope scope(bank);
        token = scope.token();
        auto closer = [](void* h) { BankReadScope::close(h); };
        const std::unique_ptr<void, decltype(closer)> a(BankReadScope::open(token.c_str()), closer);
        const std::unique_ptr<void, decltype(closer)> b(BankReadScope::open(token.c_str()), closer);
        check(a && b, "Cannot open checked snapshot");
        constexpr std::array<char, 4> marker{'r', 'i', 'f', 'f'}, riff{'R', 'I', 'F', 'F'};
        auto read = marker;
        check(BankReadScope::read(read.data(), 4, a.get()) == FLUID_OK && read == riff &&
            BankReadScope::tell(b.get()) == 0, "Cursor reads not independent");
        check(BankReadScope::seek(a.get(), -1, SEEK_END) == FLUID_OK, "Cannot seek to last byte");
        read = marker;
        check(BankReadScope::read(read.data(), 4, a.get()) == FLUID_FAILED && read == marker &&
            BankReadScope::tell(a.get()) == static_cast<fluid_long_long_t>(bank.size() - 1),
            "Failed partial read modified the cursor or destination");
        check(BankReadScope::seek(a.get(), 0, SEEK_END) == FLUID_OK &&
            BankReadScope::read(nullptr, 0, a.get()) == FLUID_OK &&
            BankReadScope::seek(a.get(), 1, SEEK_CUR) == FLUID_FAILED &&
            BankReadScope::seek(a.get(), (std::numeric_limits<fluid_long_long_t>::min)(), SEEK_CUR) == FLUID_FAILED,
            "EOF or out-of-range seek handling");
    }
    check(!BankReadScope::open(token.c_str()), "Expired token still opens");
    BankReadScope next(bank);
    check(token != next.token() && !BankReadScope::open(token.c_str()), "Reused snapshot token");
}

void check_load_fallback(const std::filesystem::path& user, const std::filesystem::path& fallback,
    BankSource fallback_source)
{
    const Sequence seq{{{0, 0x90, 60, 96}}, 5'500};
    const auto& api = FluidApi::instance();
    unsigned attempts = 0;
    unsigned notices = 0;
    try_soundfont(user, fallback, fallback_source, [&](const auto& path, BankSource source) {
        const bool custom = source == BankSource::user_pcm_sf2;
        check((attempts++ == 0) == custom && path == (custom ? user : fallback) &&
            source == (custom ? BankSource::user_pcm_sf2 : fallback_source), "Unexpected fallback attempt");
        const BankSnapshot bank(path, source);
        BankReadScope::Evidence io;
        // Exercise the real load-result classification without sending a bad bank to FluidSynth.
        const auto reject_sfload = [](fluid_synth_t*, const char*, int) { return FLUID_FAILED; };
        Render render(api, seq, bank, io, custom ? +reject_sfload : nullptr);
        std::array<float, 2 * pull_frames> pcm{};
        check(!custom && io.sample_bytes > 0 && render.pull(pcm) > 0 &&
            std::any_of(pcm.begin(), pcm.end(), [](float f) { return std::abs(f) > 1e-5f; }),
            "Verified default did not produce PCM after sfload failure");
    }, [&](const BankRejected& error) {
        ++notices;
        check(std::string_view(error.what()).starts_with("sfload rejected"), "Wrong rejection class");
    });
    check(attempts == 2 && notices == 1, "Expected one default attempt and one user rejection notice");

    attempts = 0;
    try_soundfont(user, fallback, fallback_source, [&](const auto& path, BankSource source) {
        ++attempts;
        check(path == user && source == BankSource::user_pcm_sf2, "Successful custom load attempted fallback");
    }, [](const BankRejected&) { throw std::runtime_error("Successful custom load reported a rejection"); });
    check(attempts == 1, "Expected exactly one successful custom attempt");

    attempts = 0;
    try {
        try_soundfont(user, fallback, fallback_source, [&](const auto&, BankSource source) {
            ++attempts;
            check(source == BankSource::user_pcm_sf2, "Initialization fault triggered fallback");
            throw std::runtime_error("injected initialization failure");
        }, [](const BankRejected&) { throw std::runtime_error("Runtime failure mislabeled as bank rejection"); });
        check(false, "Initialization fault swallowed");
    } catch (const std::runtime_error& error) {
        check(std::string_view(error.what()) == "injected initialization failure" && attempts == 1,
            "Initialization diagnostic or fallback count changed");
    }
}
} // namespace

int wmain(int argc, wchar_t* argv[])
{
    try {
        check(argc >= 2 && argc <= 4,
            "Expected midi-bank-gate-test <known-good.sf2> [approved-default.sf3 [approved-gervill.sf2]]");
        check_policy();
        check_callbacks(argv[1]);
        if (argc >= 3) check_load_fallback(argv[1], argv[2], BankSource::shipped_sf3);
        if (argc == 4) check_load_fallback(argv[1], argv[3], BankSource::prototype_gervill);
        std::cout << "SoundFont policy and bounded cursor checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "midi-bank-gate-test: " << error.what() << '\n';
        return 1;
    }
}
