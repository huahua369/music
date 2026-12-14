// MIDI 渲染：FluidSynth 2.6.3 以 LoadLibrary 动态加载（不进 exe 导入表），
// 默认音色固定为 midi-runtime/default.sf3，加载前校验 SHA-256。缺少运行时
// 或音色时只影响 MIDI，其它格式照常播放。
#include "audio/MidiSynth.h"
#include "audio/AlgoMidiRenderer.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <utility>
#include <vector>

// FluidSynth 2.x 的最小 ABI 声明：只用于 decltype 取函数指针类型和
// GetProcAddress，不参与静态链接。签名与上游 2.6.3 的公开头一致。
extern "C" {
struct _fluid_settings_t;
struct _fluid_synth_t;
int fluid_version(int*, int*, int*);
int fluid_audio_driver_register(const char**);
struct _fluid_settings_t* new_fluid_settings();
void delete_fluid_settings(struct _fluid_settings_t*);
int fluid_settings_setnum(struct _fluid_settings_t*, const char*, double);
int fluid_settings_setint(struct _fluid_settings_t*, const char*, int);
struct _fluid_synth_t* new_fluid_synth(struct _fluid_settings_t*);
void delete_fluid_synth(struct _fluid_synth_t*);
int fluid_synth_sfload(struct _fluid_synth_t*, const char*, int);
int fluid_synth_write_float(struct _fluid_synth_t*, int, void*, int, int, void*, int, int);
int fluid_synth_noteon(struct _fluid_synth_t*, int, int, int);
int fluid_synth_noteoff(struct _fluid_synth_t*, int, int);
int fluid_synth_cc(struct _fluid_synth_t*, int, int, int);
int fluid_synth_program_change(struct _fluid_synth_t*, int, int);
int fluid_synth_key_pressure(struct _fluid_synth_t*, int, int, int);
int fluid_synth_channel_pressure(struct _fluid_synth_t*, int, int);
int fluid_synth_pitch_bend(struct _fluid_synth_t*, int, int);
int fluid_synth_all_notes_off(struct _fluid_synth_t*, int);
}

namespace music::audio {
namespace fs = std::filesystem;
namespace {

constexpr std::uint64_t kDefaultBankBytes = 39'900'972;
// MuseScore_General 0.2.0 SF3，与 docs/decisions/midi-default-bank.md 固定值一致。
constexpr char kDefaultBankSha256[] =
	"5b85b6c2c61d10b2b91cddd41efcce7b25cd31c8271d511c73afafbef20b6fa3";

constexpr int kBlockFrames = 1024;
constexpr unsigned kReleaseFadeFrames = 960;   // 最后 20 ms 收尾

std::string utf8(const fs::path& path)
{
	const auto text = path.u8string();
	return { reinterpret_cast<const char*>(text.data()), text.size() };
}

#define MUSIC_MIDI_SYMBOLS(X) \
	X(fluid_version) X(fluid_audio_driver_register) X(new_fluid_settings) \
	X(delete_fluid_settings) X(fluid_settings_setnum) X(fluid_settings_setint) \
	X(new_fluid_synth) X(delete_fluid_synth) X(fluid_synth_sfload) \
	X(fluid_synth_write_float) X(fluid_synth_noteon) X(fluid_synth_noteoff) \
	X(fluid_synth_cc) X(fluid_synth_program_change) X(fluid_synth_key_pressure) \
	X(fluid_synth_channel_pressure) X(fluid_synth_pitch_bend) \
	X(fluid_synth_all_notes_off)

class FluidApi {
public:
	FluidApi() = default;
	~FluidApi()
	{
		if (module_)
			FreeLibrary(module_);
	}

	FluidApi(const FluidApi&) = delete;
	FluidApi& operator=(const FluidApi&) = delete;

#define MUSIC_MIDI_DECLARE(name) decltype(&::name) name = nullptr;
	MUSIC_MIDI_SYMBOLS(MUSIC_MIDI_DECLARE)
#undef MUSIC_MIDI_DECLARE

	bool open(std::string* error)
	{
		const fs::path file = midi_runtime_dir() / L"libfluidsynth-3.dll";
		module_ = LoadLibraryExW(file.c_str(), nullptr,
			LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
		if (!module_)
		{
			*error = "MIDI 运行时不可用：无法加载 midi-runtime\\libfluidsynth-3.dll"
				"（Win32 " + std::to_string(GetLastError()) + "）";
			return false;
		}
#define MUSIC_MIDI_BIND(name) \
		if (!bind(name, #name)) \
		{ \
			*error = std::string("MIDI 运行时缺少导出: ") + #name; \
			return false; \
		}
		MUSIC_MIDI_SYMBOLS(MUSIC_MIDI_BIND)
#undef MUSIC_MIDI_BIND

		int major = 0, minor = 0, patch = 0;
		fluid_version(&major, &minor, &patch);
		if (major != 2 || minor < 6 || (minor == 6 && patch < 3))
		{
			*error = "MIDI 运行时需要 FluidSynth 2.6.3 或兼容版本（当前 " +
				std::to_string(major) + "." + std::to_string(minor) + "." +
				std::to_string(patch) + "）";
			return false;
		}

		// 输出由 SDL 负责：在任何 settings/synth 创建前关掉 FluidSynth 的
		// 音频设备探测。传 {nullptr} 是模块级的「无驱动」注册。
		const char* no_audio_drivers[]{ nullptr };
		if (fluid_audio_driver_register(no_audio_drivers) != 0)
		{
			*error = "MIDI 运行时无法关闭自带音频驱动";
			return false;
		}
		return true;
	}

private:
	template <typename T>
	bool bind(T& fn, const char* name)
	{
		const auto raw = GetProcAddress(module_, name);
		if (!raw)
			return false;
		static_assert(sizeof(fn) == sizeof(raw));
		std::memcpy(&fn, &raw, sizeof(fn));   // GetProcAddress 的 ABI 转换
		return true;
	}

	HMODULE module_ = nullptr;
};

#undef MUSIC_MIDI_SYMBOLS

const FluidApi* api_instance(std::string* error)
{
	static std::once_flag once;
	static FluidApi* api = nullptr;
	static std::string failure;
	std::call_once(once, []
	{
		auto candidate = std::make_unique<FluidApi>();
		if (candidate->open(&failure))
			api = candidate.release();
	});
	if (!api && error)
		*error = failure;
	return api;
}

bool sha256_file(const fs::path& path, std::array<std::uint8_t, 32>& digest,
	std::string* error)
{
	HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
		OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
	if (file == INVALID_HANDLE_VALUE)
	{
		*error = "无法读取默认音色 midi-runtime\\default.sf3";
		return false;
	}

	BCRYPT_ALG_HANDLE algorithm = nullptr;
	BCRYPT_HASH_HANDLE hash = nullptr;
	bool ok = false;
	do
	{
		if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&algorithm,
			BCRYPT_SHA256_ALGORITHM, nullptr, 0)))
			break;

		ULONG object_length = 0;
		ULONG produced = 0;
		if (!BCRYPT_SUCCESS(BCryptGetProperty(algorithm, BCRYPT_OBJECT_LENGTH,
			reinterpret_cast<PUCHAR>(&object_length), sizeof(object_length),
			&produced, 0)))
			break;

		std::vector<std::uint8_t> object(object_length);
		if (!BCRYPT_SUCCESS(BCryptCreateHash(algorithm, &hash, object.data(),
			object_length, nullptr, 0, 0)))
			break;

		std::vector<std::uint8_t> buffer(1 << 16);
		DWORD got = 0;
		bool read_ok = true;
		while (ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()),
			&got, nullptr) && got > 0)
		{
			if (!BCRYPT_SUCCESS(BCryptHashData(hash, buffer.data(), got, 0)))
			{
				read_ok = false;
				break;
			}
		}
		if (!read_ok)
			break;

		if (!BCRYPT_SUCCESS(BCryptFinishHash(hash, digest.data(),
			static_cast<ULONG>(digest.size()), 0)))
			break;
		ok = true;
	} while (false);

	if (hash)
		BCryptDestroyHash(hash);
	if (algorithm)
		BCryptCloseAlgorithmProvider(algorithm, 0);
	CloseHandle(file);
	if (!ok)
		*error = "计算默认音色校验值时失败";
	return ok;
}

bool verify_default_bank(const fs::path& bank, std::string* error)
{
	std::error_code ec;
	const auto size = fs::file_size(bank, ec);
	if (ec)
	{
		*error = "缺少默认音色 midi-runtime\\default.sf3";
		return false;
	}
	if (size != kDefaultBankBytes)
	{
		*error = "默认音色文件大小与固定版本不一致";
		return false;
	}

	std::array<std::uint8_t, 32> digest{};
	if (!sha256_file(bank, digest, error))
		return false;

	static const char* kHex = "0123456789abcdef";
	std::string text;
	text.reserve(digest.size() * 2);
	for (const auto b : digest)
	{
		text.push_back(kHex[b >> 4]);
		text.push_back(kHex[b & 0xf]);
	}
	if (text != kDefaultBankSha256)
	{
		*error = "默认音色校验失败：内容与固定版本不一致";
		return false;
	}
	return true;
}

} // namespace

fs::path midi_runtime_dir()
{
	std::wstring buffer(32768, L'\0');
	const DWORD size = GetModuleFileNameW(nullptr, buffer.data(),
		static_cast<DWORD>(buffer.size()));
	if (!size || size >= buffer.size())
		return {};
	buffer.resize(size);
	return fs::path(buffer).parent_path() / L"midi-runtime";
}

struct MidiRenderer::Impl {
	const MidiSequence* sequence = nullptr;
	const FluidApi* api = nullptr;
	fs::path bank;
	_fluid_settings_t* settings = nullptr;
	_fluid_synth_t* synth = nullptr;
	int soundfont = -1;
	std::uint64_t frame = 0;
	std::size_t event = 0;
	bool released = false;

	std::uint64_t total() const
	{
		return sequence ? sequence->end_frame + kMidiTailFrames : 0;
	}

	void destroy_synth()
	{
		if (synth)
		{
			api->delete_fluid_synth(synth);
			synth = nullptr;
		}
		soundfont = -1;
	}

	void reset_position()
	{
		frame = 0;
		event = 0;
		released = false;
	}

	bool create_synth(std::string* error)
	{
		if (!settings)
		{
			settings = api->new_fluid_settings();
			if (!settings)
			{
				*error = "MIDI 无法创建设置对象";
				return false;
			}
			if (api->fluid_settings_setnum(settings, "synth.sample-rate",
					static_cast<double>(kMidiSampleRate)) != 0 ||
				api->fluid_settings_setint(settings, "synth.cpu-cores", 1) != 0 ||
				api->fluid_settings_setint(settings, "synth.reverb.active", 0) != 0 ||
				api->fluid_settings_setint(settings, "synth.chorus.active", 0) != 0)
			{
				*error = "MIDI 无法配置 FluidSynth";
				return false;
			}
		}

		destroy_synth();
		synth = api->new_fluid_synth(settings);
		if (!synth)
		{
			*error = "MIDI 无法创建 FluidSynth 实例";
			return false;
		}
		const std::string bank_text = utf8(bank);
		soundfont = api->fluid_synth_sfload(synth, bank_text.c_str(), 1);
		if (soundfont < 0)
		{
			destroy_synth();
			*error = "MIDI 默认音色加载失败";
			return false;
		}
		reset_position();
		return true;
	}

	void dispatch(const MidiEvent& e)
	{
		const int channel = e.status & 15;
		switch (e.status >> 4)
		{
		case 8: api->fluid_synth_noteoff(synth, channel, e.a); break;
		case 9:
			if (e.b)
				api->fluid_synth_noteon(synth, channel, e.a, e.b);
			else
				api->fluid_synth_noteoff(synth, channel, e.a);
			break;
		case 10: api->fluid_synth_key_pressure(synth, channel, e.a, e.b); break;
		case 11: api->fluid_synth_cc(synth, channel, e.a, e.b); break;
		case 12: api->fluid_synth_program_change(synth, channel, e.a); break;
		case 13: api->fluid_synth_channel_pressure(synth, channel, e.b); break;
		case 14:
			api->fluid_synth_pitch_bend(synth, channel, e.a | (static_cast<int>(e.b) << 7));
			break;
		}
	}

	std::uint64_t pull(float* out, std::uint64_t frames)
	{
		const std::uint64_t total_frames = total();
		if (!synth || !sequence || !out || frames == 0 || frame >= total_frames)
			return 0;

		const std::uint64_t count = std::min(frames, total_frames - frame);
		std::uint64_t done = 0;
		while (done < count)
		{
			while (event < sequence->events.size() &&
				sequence->events[event].frame <= frame)
			{
				dispatch(sequence->events[event]);
				++event;
			}
			if (!released && frame >= sequence->end_frame)
			{
				// EOT：收掉延音踏板与仍在响的音，尾巴只留自然释放。
				for (int channel = 0; channel < 16; ++channel)
				{
					api->fluid_synth_cc(synth, channel, 64, 0);
					api->fluid_synth_cc(synth, channel, 66, 0);
					api->fluid_synth_all_notes_off(synth, channel);
				}
				released = true;
			}

			std::uint64_t boundary = released ? total_frames : sequence->end_frame;
			if (event < sequence->events.size())
				boundary = std::min(boundary, sequence->events[event].frame);
			if (boundary <= frame)
			{
				// 事件帧必须单调递进；跳过损坏序列里的乱序事件，避免死循环。
				if (event < sequence->events.size())
					++event;
				continue;
			}
			const std::uint64_t request = std::min({ count - done,
				boundary - frame, static_cast<std::uint64_t>(kBlockFrames) });

			float* dst = out + 2 * done;
			if (api->fluid_synth_write_float(synth, static_cast<int>(request),
				dst, 0, 2, dst, 1, 2) != 0)
				return done;

			const std::uint64_t taper = total_frames - kReleaseFadeFrames;
			for (std::uint64_t i = frame < taper ? taper - frame : 0; i < request; ++i)
			{
				const float gain = static_cast<float>(total_frames - frame - i - 1) /
					static_cast<float>(kReleaseFadeFrames);
				dst[2 * i] *= gain;
				dst[2 * i + 1] *= gain;
			}
			done += request;
			frame += request;
		}
		return done;
	}
};

MidiRenderer::MidiRenderer() = default;

MidiRenderer::~MidiRenderer()
{
	close();
}

bool midi_runtime_available()
{
	std::string error;
	const FluidApi* api = api_instance(&error);
	if (!api)
		return false;
	return verify_default_bank(midi_runtime_dir() / L"default.sf3", &error);
}

bool MidiRenderer::open(const MidiSequence& sequence, const MidiConfig& config,
	std::string* error)
{
	(void)config;   // 音色库后端使用固定 SF3；调音参数只对算法后端生效。
	if (impl_ && impl_->synth)
		return true;

	const FluidApi* api = api_instance(error);
	if (!api)
		return false;

	const fs::path bank = midi_runtime_dir() / L"default.sf3";
	if (!verify_default_bank(bank, error))
		return false;

	auto impl = std::make_unique<Impl>();
	impl->sequence = &sequence;
	impl->api = api;
	impl->bank = bank;
	if (!impl->create_synth(error))
		return false;
	impl_ = std::move(impl);
	return true;
}

void MidiRenderer::close()
{
	if (!impl_)
		return;
	impl_->destroy_synth();
	if (impl_->settings)
	{
		impl_->api->delete_fluid_settings(impl_->settings);
		impl_->settings = nullptr;
	}
	impl_.reset();
}

bool MidiRenderer::is_open() const
{
	return impl_ && impl_->synth;
}

std::uint64_t MidiRenderer::total_frames() const
{
	return impl_ ? impl_->total() : 0;
}

std::uint64_t MidiRenderer::read(float* out, std::uint64_t frames)
{
	return impl_ ? impl_->pull(out, frames) : 0;
}

bool MidiRenderer::seek(std::uint64_t frame)
{
	if (!impl_ || !impl_->synth)
		return false;
	frame = std::min(frame, impl_->total());
	if (frame < impl_->frame)
	{
		std::string error;
		if (!impl_->create_synth(&error))
			return false;
	}
	std::array<float, 2 * kBlockFrames> discard{};
	while (impl_->frame < frame)
	{
		const auto request = std::min<std::uint64_t>(frame - impl_->frame,
			static_cast<std::uint64_t>(kBlockFrames));
		if (impl_->pull(discard.data(), request) != request)
			return false;
	}
	return true;
}

const char* midi_backend_name(MidiBackendKind kind)
{
	switch (kind)
	{
	case MidiBackendKind::Algorithm: return "算法合成";
	case MidiBackendKind::FluidSynth: return "音色库 (FluidSynth)";
	default: return "自动";
	}
}

MidiBackendKind midi_backend_from_index(int index)
{
	if (index == 0)
		return MidiBackendKind::Auto;
	if (index == 2)
		return MidiBackendKind::FluidSynth;
	// 无法识别的值（含缺键与越界）一律回退到零依赖的算法合成。
	return MidiBackendKind::Algorithm;
}

MidiConfig make_default_midi_config()
{
	return MidiConfig{};
}

std::unique_ptr<IMidiRenderer> create_midi_renderer(MidiBackendKind kind)
{
	if (kind == MidiBackendKind::Algorithm)
		return std::make_unique<AlgoMidiRenderer>();
	if (kind == MidiBackendKind::FluidSynth)
		return std::make_unique<MidiRenderer>();
	// Auto：运行时完整时优先音色库（听感更好），否则算法合成。
	if (midi_runtime_available())
		return std::make_unique<MidiRenderer>();
	return std::make_unique<AlgoMidiRenderer>();
}

} // namespace music::audio
