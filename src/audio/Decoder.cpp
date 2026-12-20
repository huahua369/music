// Decoder.cpp: 基于 dr_libs 的 WAV / MP3 / FLAC、stb_vorbis 的 OGG Vorbis
// 与 opusfile 的 Opus 解码实现。
#include "Decoder.h"

#include "audio/MidiFile.h"
#include "audio/PcmCache.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>

#define DR_WAV_IMPLEMENTATION
#define DR_MP3_IMPLEMENTATION
#define DR_FLAC_IMPLEMENTATION
#include <dr_flac.h>
#include <dr_mp3.h>
#include <dr_wav.h>

// opusfile 只用来解 .opus（内部自带 libopus + libogg）；Opus 的解码输出
// 固定 48 kHz，op_read_float_stereo() 直接给交错 float32 立体声。
// vcpkg 的头文件在 include/opus/ 下（与 TagLib 的 opusfile.h 不同）。
#include <opus/opusfile.h>

// M4A/AAC 走 Windows Media Foundation（Windows 10/11 自带 AAC 解码器，
// 不引入第三方二进制）。SourceReader 同步模式，输出请求 float32。
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <combaseapi.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <propvarutil.h>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "ole32.lib")

// stb_vorbis 是 header-only（vcpkg 的 stb 端口直接提供 .c）。在本 TU 内展开实现；
// 不定义 STB_VORBIS_NO_STDIO，以便用 FILE* 流式读取（大文件无需整块载入内存）。
// 其实现内部有一处 MSVC 的 C4701 误报，仅在这个 include 期间关闭，不影响本项目代码。
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4701)
#endif
#define STB_VORBIS_IMPLEMENTATION
#include <stb_vorbis.c>
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace music::audio {
namespace fs = std::filesystem;
namespace {

constexpr std::size_t kPreviewOpusOpenBytes = 4 << 20;
constexpr std::size_t kPreviewFlacAllocBytes = 4 << 20;
constexpr auto kUnlimitedRead = (std::numeric_limits<std::size_t>::max)();

// OGG 句柄：stb_vorbis 以 close_on_free=0 打开，FILE* 由 Decoder 自己持有并释放，
// 避免「打开失败时谁负责 fclose」的歧义。
struct OggHandle {
	stb_vorbis* decoder = nullptr;
	FILE* file = nullptr;
};

// opusfile 的流包装：它按 C 回调读写一段不透明流，并在 op_free 时调用 close。
// closed 标志用来兜住「open 失败时到底关没关」的歧义 —— 无论哪条路径，
// 关两次都不会出事。
struct OpusStream {
	FILE* file = nullptr;
	bool closed = false;
	std::size_t budget = kUnlimitedRead;
	std::stop_token stop;
};

struct OpusHandle {
	OggOpusFile* of = nullptr;
	OpusStream* stream = nullptr;
};

// Media Foundation 句柄：SourceReader 同步模式。COM/MF 的初始化归属记录在
// 标志里，close 时按「谁初始化谁释放」配对——解码线程可能已被别的组件
// 初始化过 COM（RPC_E_CHANGED_MODE），那种情况我们不能替它 Uninit。
struct MfHandle {
	IMFSourceReader* reader = nullptr;
	bool mf_started = false;    // 本实例调用过 MFStartup
	bool com_owned = false;     // 本实例调用过 CoInitializeEx
};

// MIDI 句柄：SMF 事件流与可切换渲染后端。open() 只解析 SMF（曲库扫描
// 可以廉价拿到时长），prepare() 才创建渲染器，避免扫描时加载 40 MB 音色。
struct MidiHandle {
	MidiSequence sequence;
	std::unique_ptr<IMidiRenderer> renderer;
};

int opus_stream_read(void* stream, unsigned char* ptr, int nbytes)
{
	auto* st = static_cast<OpusStream*>(stream);
	if (!st || !st->file || nbytes <= 0)
		return 0;
	if (st->budget == 0 || st->stop.stop_requested())
		return -1;
	const auto size = std::min(st->budget, static_cast<std::size_t>(nbytes));
	const std::size_t got = std::fread(ptr, 1, size, st->file);
	if (st->budget != kUnlimitedRead)
		st->budget -= got;
	if (got == 0 && std::ferror(st->file))
		return -1;
	return static_cast<int>(got);
}

int opus_stream_seek(void* stream, opus_int64 offset, int whence)
{
	auto* st = static_cast<OpusStream*>(stream);
	if (!st || !st->file || st->stop.stop_requested())
		return -1;
#if defined(_WIN32)
	return _fseeki64(st->file, offset, whence) == 0 ? 0 : -1;
#else
	return fseeko(st->file, static_cast<off_t>(offset), whence) == 0 ? 0 : -1;
#endif
}

opus_int64 opus_stream_tell(void* stream)
{
	auto* st = static_cast<OpusStream*>(stream);
	if (!st || !st->file)
		return -1;
#if defined(_WIN32)
	return static_cast<opus_int64>(_ftelli64(st->file));
#else
	return static_cast<opus_int64>(ftello(st->file));
#endif
}

int opus_stream_close(void* stream)
{
	auto* st = static_cast<OpusStream*>(stream);
	if (!st)
		return 0;
	if (st->file)
	{
		std::fclose(st->file);
		st->file = nullptr;
	}
	st->closed = true;
	return 0;
}

// 只给 opusfile 用，不导出符号。
const OpusFileCallbacks kOpusCallbacks = {
	opus_stream_read,
	opus_stream_seek,
	opus_stream_tell,
	opus_stream_close,
};

FILE* open_binary_file(const std::filesystem::path& path)
{
#if defined(_WIN32)
	FILE* f = nullptr;
	// MSVC 下 path.c_str() 是 const wchar_t*，中文/Unicode 路径不走本地代码页。
	if (_wfopen_s(&f, path.c_str(), L"rb") != 0)
		return nullptr;
	return f;
#else
	return std::fopen(path.c_str(), "rb");
#endif
}

std::string lower_extension(const std::filesystem::path& path)
{
	std::string ext = path.extension().string();
	std::transform(ext.begin(), ext.end(), ext.begin(),
		[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return ext;
}

void set_error(std::string* error, std::string message)
{
	if (error)
		*error = std::move(message);
}

struct WavDataChunk {
	bool found = false;
	drwav_uint64 declared = 0;
};

drwav_uint64 record_wav_size(void* user, drwav_read_proc, drwav_seek_proc, void*,
	const drwav_chunk_header* chunk, drwav_container container, const drwav_fmt*)
{
	const bool data = ((container == drwav_container_riff || container == drwav_container_rifx) &&
		std::memcmp(chunk->id.fourcc, "data", 4) == 0) ||
		(container == drwav_container_w64 && std::memcmp(chunk->id.guid, drwavGUID_W64_DATA, 16) == 0);
	if (data)
		*static_cast<WavDataChunk*>(user) = {true, chunk->sizeInBytes};
	return 0;
}

bool init_wav(drwav* wav, const std::filesystem::path& path, bool preview)
{
	WavDataChunk data;
	const auto chunk = preview ? record_wav_size : nullptr;
#if defined(_WIN32)
	if (!drwav_init_file_ex_w(wav, path.c_str(), chunk, &data, 0, nullptr))
#else
	if (!drwav_init_file_ex(wav, path.c_str(), chunk, &data, 0, nullptr))
#endif
		return false;
	// dr_wav 容许声明的 data 超过 EOF。播放仍可用实际数据，波形不补画。
	if (preview && (!data.found || data.declared != wav->dataChunkDataSize))
	{
		drwav_uninit(wav);
		return false;
	}
	return true;
}

bool init_mp3(drmp3* mp3, const std::filesystem::path& path)
{
#if defined(_WIN32)
	return drmp3_init_file_w(mp3, path.c_str(), nullptr) != 0;
#else
	return drmp3_init_file(mp3, path.c_str(), nullptr) != 0;
#endif
}

drflac* open_flac(const std::filesystem::path& path, bool preview)
{
	// dr_flac 会将可选的 seek table 并入主分配；波形顺序读取不需要大表。
	static const drflac_allocation_callbacks limit{
		nullptr,
		[](std::size_t size, void*) -> void* {
			return size <= kPreviewFlacAllocBytes ? std::malloc(size) : nullptr;
		},
		nullptr,
		[](void* buffer, void*) { std::free(buffer); }
	};
#if defined(_WIN32)
	return drflac_open_file_w(path.c_str(), preview ? &limit : nullptr);
#else
	return drflac_open_file(path.c_str(), preview ? &limit : nullptr);
#endif
}

} // namespace

Decoder::Decoder() = default;

Decoder::Decoder(Decoder&& other) noexcept
	: kind_(other.kind_)
	, file_(other.file_)
	, sample_rate_(other.sample_rate_)
	, channels_(other.channels_)
	, total_frames_(other.total_frames_)
	, start_trim_(other.start_trim_)
	, end_trim_(other.end_trim_)
	, total_raw_(other.total_raw_)
	, raw_pos_(other.raw_pos_)
	, trim_skip_(other.trim_skip_)
	, scratch_(std::move(other.scratch_))
	, midi_config_(other.midi_config_)
	, pcm_cache_(std::move(other.pcm_cache_))
	, pcm_cache_enabled_(other.pcm_cache_enabled_)
	, source_path_(std::move(other.source_path_))
{
	other.kind_ = Kind::None;
	other.file_ = nullptr;
	other.sample_rate_ = 0;
	other.channels_ = 0;
	other.total_frames_ = 0;
	other.pcm_cache_ = {};
}

Decoder& Decoder::operator=(Decoder&& other) noexcept
{
	if (this != &other)
	{
		close();
		kind_ = other.kind_;
		file_ = other.file_;
		sample_rate_ = other.sample_rate_;
		channels_ = other.channels_;
		total_frames_ = other.total_frames_;
		start_trim_ = other.start_trim_;
		end_trim_ = other.end_trim_;
		total_raw_ = other.total_raw_;
		raw_pos_ = other.raw_pos_;
		trim_skip_ = other.trim_skip_;
		scratch_ = std::move(other.scratch_);
		midi_config_ = other.midi_config_;
		pcm_cache_ = std::move(other.pcm_cache_);
		pcm_cache_enabled_ = other.pcm_cache_enabled_;
		source_path_ = std::move(other.source_path_);

		other.kind_ = Kind::None;
		other.file_ = nullptr;
		other.sample_rate_ = 0;
		other.channels_ = 0;
		other.total_frames_ = 0;
		other.pcm_cache_ = {};
	}
	return *this;
}

Decoder::~Decoder()
{
	close();
}

bool Decoder::open(const std::filesystem::path& path, std::string* error)
{
	return open_impl(path, error, 0.0, {});
}

bool Decoder::open_for_waveform(const std::filesystem::path& path, double duration_ms, std::stop_token stop)
{
	if (!(duration_ms > 0.0 && duration_ms <= 3'600'000.0))
		return false;
	return open_impl(path, nullptr, duration_ms, std::move(stop));
}

bool Decoder::prepare(std::string* error)
{
	if (kind_ == Kind::None)
		return false;
	if (pcm_cache_.valid())
		return true;   // 已建缓存（重复 prepare 幂等）

	// MIDI 先建算法渲染器：后台解码线程要用它渲染，不能推迟。
	if (kind_ == Kind::Midi)
	{
		auto* midi = static_cast<MidiHandle*>(file_);
		if (!midi)
			return false;
		if (!midi->renderer || !midi->renderer->is_open())
		{
			auto renderer = create_midi_renderer();
			if (!renderer->open(midi->sequence, midi_config_, error))
				return false;
			midi->renderer = std::move(renderer);
		}
	}

	// FLAC / MP3 / MIDI 走整曲 PCM 缓存；波形副本与缓存解码器自身不进这里。
	// 其它格式（WAV 本身就是 PCM，OGG/Opus/MF 流式）保持原样。
	if (pcm_cache_enabled_ && !source_path_.empty() && total_frames_ > 0 &&
		(kind_ == Kind::Flac || kind_ == Kind::Mp3 || kind_ == Kind::Midi))
	{
		std::error_code ec;
		const auto ftime = fs::last_write_time(source_path_, ec);
		const std::uint64_t mtime = ec ? 0 : static_cast<std::uint64_t>(ftime.time_since_epoch().count());
		const std::uint64_t size = static_cast<std::uint64_t>(fs::file_size(source_path_, ec));
		pcm_cache_ = PcmCache::open(source_path_, size, mtime, sample_rate_, total_frames_,
			kind_ == Kind::Midi, &midi_config_, error);
		// 建缓存失败时 pcm_cache_ 无效，read_stereo/seek 自动走原流式路径。
	}
	return true;
}

bool Decoder::open_impl(const std::filesystem::path& path, std::string* error, double preview_ms, std::stop_token stop)
{
	close();

	const bool preview = preview_ms > 0.0;
	source_path_ = preview ? std::filesystem::path{} : path;
	const std::string ext = lower_extension(path);
	if (ext.empty())
	{
		set_error(error, "文件没有扩展名，无法判断音频格式");
		return false;
	}

	if (ext == ".wav")
	{
		auto* wav = new drwav{};
		if (!init_wav(wav, path, preview))
		{
			delete wav;
			set_error(error, "无法解析 WAV 文件");
			return false;
		}
		kind_ = Kind::Wav;
		file_ = wav;
		sample_rate_ = static_cast<int>(wav->sampleRate);
		channels_ = static_cast<int>(wav->channels);
		total_frames_ = wav->totalPCMFrameCount;
	}
	else if (ext == ".mp3")
	{
		auto* mp3 = new drmp3{};
		if (!init_mp3(mp3, path))
		{
			delete mp3;
			set_error(error, "无法解析 MP3 文件");
			return false;
		}
		kind_ = Kind::Mp3;
		file_ = mp3;
		sample_rate_ = static_cast<int>(mp3->sampleRate);
		channels_ = static_cast<int>(mp3->channels);
		// LAME/Xing 标签的编码延迟与填充（真 gapless 裁剪）：无标签时
		// 两者为 0。total_frames 扣除两段，引擎帧域即「真实音频」域。
		start_trim_ = mp3->delayInPCMFrames;
		end_trim_ = mp3->paddingInPCMFrames;
		const std::uint64_t trims = start_trim_ + end_trim_;
		// 无 Xing/Info 帧数时这个调用会完整扫曲。波形已从播放得到帧数，
		// 由实际读出的 PCM 验证该长度；不在不可取消的 open 中再扫一遍。
		total_raw_ = preview && mp3->totalPCMFrameCount == DRMP3_UINT64_MAX
			? static_cast<std::uint64_t>(std::llround(preview_ms * sample_rate_ / 1000.0)) + trims
			: drmp3_get_pcm_frame_count(mp3);
		total_frames_ = total_raw_ > trims ? total_raw_ - trims : total_raw_;
		trim_skip_ = start_trim_;
		raw_pos_ = 0;
	}
	else if (ext == ".flac")
	{
		drflac* flac = open_flac(path, preview);
		if (!flac)
		{
			set_error(error, "无法解析 FLAC 文件");
			return false;
		}
		kind_ = Kind::Flac;
		file_ = flac;
		sample_rate_ = static_cast<int>(flac->sampleRate);
		channels_ = static_cast<int>(flac->channels);
		total_frames_ = flac->totalPCMFrameCount;
	}
	else if (ext == ".mid" || ext == ".midi")
	{
		// 波形任务不解析 MIDI（播放时由 synth 实时渲染，没有文件 PCM）。
		if (preview)
			return false;
		auto* midi = new MidiHandle;
		try
		{
			midi->sequence = read_midi_file(path, true);
		}
		catch (const std::exception& ex)
		{
			delete midi;
			set_error(error, std::string("MIDI: ") + ex.what());
			return false;
		}
		kind_ = Kind::Midi;
		file_ = midi;
		sample_rate_ = kMidiSampleRate;
		channels_ = 2;
		total_frames_ = midi->sequence.end_frame + kMidiTailFrames;
	}
	else if (ext == ".m4a" || ext == ".wma")
	{
		// MF 的帧数来自估计时长，read_stereo 也不保留包尾；不打开第二个 SourceReader。
		if (preview)
			return false;
		// WMA 同样走 Media Foundation：系统自带媒体源与解码器，与 M4A
		// 共用一条 SourceReader 路径。AIFF 没有内置 MF 媒体源（实测
		// SourceResolver 直接失败），未收录。
		if (!open_mf(path, error))
			return false;
	}
	else if (ext == ".ogg" || ext == ".oga" || ext == ".opus")
	{
		// .ogg 里也可能装的是 Opus（不少编码器与下载源就这么命名），
		// 先按 Vorbis 试，失败再换 opusfile；.opus 直接走 opusfile。
		bool opened = false;
		// Vorbis 的 stdio 路径没有读取预算，标签按声明长度分配；
		// 不在波形任务中重复解析，只试支持限额读取的 Opus。
		if (!preview && ext != ".opus")
			opened = open_vorbis(path, error);
		if (!opened && !open_opus(path, error, preview, std::move(stop)))
		{
			if (ext != ".opus")
				set_error(error, "无法解析 OGG 文件：既不是 Vorbis 也不是 Opus");
			return false;
		}
	}
	else
	{
		set_error(error, "暂不支持该音频格式: " + ext);
		return false;
	}

	if (sample_rate_ <= 0)
	{
		close();
		set_error(error, "音频采样率无效");
		return false;
	}
	if (channels_ <= 0)
	{
		close();
		set_error(error, "音频声道数无效");
		return false;
	}
	// 部分流式文件无法预先得知总帧数，仍允许播放；时长显示为 0。
	return true;
}

bool Decoder::open_vorbis(const std::filesystem::path& path, std::string* error)
{
	FILE* f = open_binary_file(path);
	if (!f)
	{
		set_error(error, "无法打开 OGG 文件");
		return false;
	}
	int vorbis_error = 0;
	stb_vorbis* vorbis = stb_vorbis_open_file(f, 0, &vorbis_error, nullptr);
	if (!vorbis)
	{
		std::fclose(f);
		set_error(error, "不是 OGG Vorbis 流");
		return false;
	}
	const stb_vorbis_info info = stb_vorbis_get_info(vorbis);
	kind_ = Kind::Ogg;
	file_ = new OggHandle{ vorbis, f };
	sample_rate_ = static_cast<int>(info.sample_rate);
	channels_ = info.channels;
	total_frames_ = stb_vorbis_stream_length_in_samples(vorbis);
	// 计算总长度会移动解码位置，显式回到开头。
	stb_vorbis_seek_start(vorbis);
	return true;
}

bool Decoder::open_opus(const std::filesystem::path& path, std::string* error, bool preview, std::stop_token stop)
{
	auto* stream = new OpusStream{};
	if (preview)
		stream->budget = kPreviewOpusOpenBytes;
	stream->stop = std::move(stop);
	stream->file = open_binary_file(path);
	if (!stream->file)
	{
		delete stream;
		set_error(error, "无法打开 Opus 文件");
		return false;
	}

	int opus_error = 0;
	OggOpusFile* of = op_open_callbacks(stream, &kOpusCallbacks,
		nullptr, 0, &opus_error);
	if (!of)
	{
		// open 失败时流未必被 opusfile 关闭，靠 closed 标志兜底，关两次也安全。
		if (!stream->closed)
			opus_stream_close(stream);
		delete stream;
		set_error(error, "不是 Opus 流（错误码 " + std::to_string(opus_error) + "）");
		return false;
	}
	stream->budget = kUnlimitedRead;

	kind_ = Kind::Opus;
	file_ = new OpusHandle{ of, stream };
	// Opus 解码输出固定 48 kHz；op_read_float_stereo() 永远给双声道。
	sample_rate_ = 48000;
	channels_ = 2;
	const opus_int64 frames = op_pcm_total(of, -1);
	// 流式源可能报不出总长，保留 0 表示「未知」，仍可播放。
	total_frames_ = frames > 0 ? static_cast<std::uint64_t>(frames) : 0;
	return true;
}

// M4A/AAC：Media Foundation SourceReader（同步模式）。系统自带 AAC 解码器，
// 输出请求 float32、保留原生采样率与声道数——与 dr_libs 系解码器的口径
// 一致（多声道由 read_stereo 取前两声道）。
bool Decoder::open_mf(const std::filesystem::path& path, std::string* error)
{
	auto fail = [&](const char* message, MfHandle* h)
	{
		if (h)
		{
			if (h->reader)
				h->reader->Release();
			if (h->mf_started)
				MFShutdown();
			if (h->com_owned)
				CoUninitialize();
			delete h;
		}
		set_error(error, message);
		return false;
	};

	// COM：解码可能发生在音频回调线程。S_OK/S_FALSE 都要求配对 Uninit；
	// RPC_E_CHANGED_MODE 表示模式不同但已初始化，此时不拥有、不配对。
	HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	auto* h = new MfHandle();
	if (hr == S_OK || hr == S_FALSE)
		h->com_owned = true;
	else if (hr != RPC_E_CHANGED_MODE)
		return fail("COM 初始化失败", h);

	if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE)))
		return fail("Media Foundation 初始化失败", h);
	h->mf_started = true;

	IMFSourceReader* reader = nullptr;
	if (FAILED(MFCreateSourceReaderFromURL(path.c_str(), nullptr, &reader)))
		return fail("无法打开音频文件", h);
	h->reader = reader;

	reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
	reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), TRUE);

	// 输出转 float32（部分类型只给主类型/子类型，让内置转换器补齐其余字段）。
	IMFMediaType* partial = nullptr;
	if (FAILED(MFCreateMediaType(&partial)))
		return fail("Media Foundation 媒体类型创建失败", h);
	partial->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
	partial->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float);
	HRESULT set_hr = reader->SetCurrentMediaType(
		static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), nullptr, partial);
	partial->Release();
	if (FAILED(set_hr))
		return fail("该文件的音频编码不受支持", h);

	// 实际生效的输出参数（转换器可能调整，以 SetCurrentMediaType 后的为准）。
	UINT32 rate = 0, channels = 0;
	IMFMediaType* actual = nullptr;
	if (SUCCEEDED(reader->GetCurrentMediaType(
			static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), &actual)) && actual)
	{
		actual->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate);
		actual->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &channels);
		actual->Release();
	}
	if (rate == 0 || channels == 0)
		return fail("音频参数无效", h);

	kind_ = Kind::MediaFoundation;
	file_ = h;
	sample_rate_ = static_cast<int>(rate);
	channels_ = static_cast<int>(channels);

	// 时长（100ns 单位）→ 总帧数估算，供进度条与结尾判定使用。
	// MF 对该属性返回 VT_UI8（部分源给 VT_I8），两种都收。
	PROPVARIANT var{};
	if (SUCCEEDED(reader->GetPresentationAttribute(
			MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &var)) &&
		(var.vt == VT_UI8 || var.vt == VT_I8))
	{
		const LONGLONG dur_100ns = var.vt == VT_I8
			? var.hVal.QuadPart
			: static_cast<LONGLONG>(var.uhVal.QuadPart);
		PropVariantClear(&var);
		if (dur_100ns > 0)
		{
			total_frames_ = static_cast<std::uint64_t>(
				dur_100ns * static_cast<LONGLONG>(rate) / 10'000'000LL);
		}
	}
	return true;
}

void Decoder::close()
{
	// 释放缓存游标。若这是最后一个持有者且曲目已切换，缓存文件随之删除。
	pcm_cache_ = {};
	source_path_.clear();

	switch (kind_)
	{
	case Kind::Wav:
	{
		auto* wav = static_cast<drwav*>(file_);
		if (wav)
		{
			drwav_uninit(wav);
			delete wav;
		}
		break;
	}
	case Kind::Mp3:
	{
		auto* mp3 = static_cast<drmp3*>(file_);
		if (mp3)
		{
			drmp3_uninit(mp3);
			delete mp3;
		}
		break;
	}
	case Kind::Flac:
		if (file_)
			drflac_close(static_cast<drflac*>(file_));
		break;
	case Kind::Ogg:
	{
		auto* handle = static_cast<OggHandle*>(file_);
		if (handle)
		{
			if (handle->decoder)
				stb_vorbis_close(handle->decoder);
			if (handle->file)
				std::fclose(handle->file);
			delete handle;
		}
		break;
	}
	case Kind::Opus:
	{
		auto* handle = static_cast<OpusHandle*>(file_);
		if (handle)
		{
			// op_free 会回调 opus_stream_close 关掉 FILE*，这里只补「没关成」的情况。
			if (handle->of)
				op_free(handle->of);
			if (handle->stream)
			{
				if (!handle->stream->closed)
					opus_stream_close(handle->stream);
				delete handle->stream;
			}
			delete handle;
		}
		break;
	}
	case Kind::MediaFoundation:
	{
		auto* h = static_cast<MfHandle*>(file_);
		if (h)
		{
			// 释放顺序：reader → MFShutdown → CoUninitialize（谁初始化谁释放）。
			if (h->reader)
				h->reader->Release();
			if (h->mf_started)
				MFShutdown();
			if (h->com_owned)
				CoUninitialize();
			delete h;
		}
		break;
	}
	case Kind::Midi:
	{
		auto* midi = static_cast<MidiHandle*>(file_);
		if (midi)
		{
			if (midi->renderer)
				midi->renderer->close();
			delete midi;
		}
		break;
	}
	case Kind::None:
		break;
	}

	kind_ = Kind::None;
	file_ = nullptr;
	sample_rate_ = 0;
	channels_ = 0;
	total_frames_ = 0;
	start_trim_ = 0;
	end_trim_ = 0;
	total_raw_ = 0;
	raw_pos_ = 0;
	trim_skip_ = 0;
	scratch_.clear();
}

double Decoder::duration_ms() const
{
	if (sample_rate_ <= 0 || total_frames_ == 0)
		return 0.0;
	return static_cast<double>(total_frames_) * 1000.0 / static_cast<double>(sample_rate_);
}

std::vector<std::pair<double, double>> Decoder::pcm_decode_ranges() const
{
	std::vector<std::pair<double, double>> out;
	if (!pcm_cache_.valid() || total_frames_ == 0)
		return out;
	const auto ranges = pcm_cache_.decoded_ranges();
	const double total = static_cast<double>(total_frames_);
	out.reserve(ranges.size());
	for (const auto& r : ranges)
	{
		out.emplace_back(r.first / total,
			std::min(1.0, static_cast<double>(r.second) / total));
	}
	return out;
}

std::uint64_t Decoder::read_stereo(float* out, std::uint64_t frames)
{
	if (!is_open() || !out || frames == 0)
		return 0;

	// PCM 缓存命中：从内存映射读取，边解码边播（未就绪时等后台线程）。
	if (pcm_cache_.valid())
		return pcm_cache_.read(out, frames);

	// MIDI：算法合成直接渲染交错 float32；未 prepare 时不产出声音。
	if (kind_ == Kind::Midi)
	{
		auto* midi = static_cast<MidiHandle*>(file_);
		if (!midi || !midi->renderer)
			return 0;
		return midi->renderer->read(out, frames);
	}

	// Media Foundation：一包一包读 IMFSample，转成立体声写进 out。
	// 极坏文件可能连续返回空样本，stall 计数避免死循环。
	if (kind_ == Kind::MediaFoundation)
	{
		auto* h = static_cast<MfHandle*>(file_);
		if (!h || !h->reader)
			return 0;
		const int src_channels = channels_ > 0 ? channels_ : 2;
		std::uint64_t written = 0;
		int stall = 0;
		while (written < frames)
		{
			DWORD flags = 0;
			IMFSample* sample = nullptr;
			const HRESULT hr = h->reader->ReadSample(
				static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), 0,
				nullptr, &flags, nullptr, &sample);
			if (FAILED(hr))
				break;
			if (flags & MF_SOURCE_READERF_ENDOFSTREAM)
			{
				if (sample)
					sample->Release();
				break;
			}
			if (!sample)
			{
				if (++stall > 64)
					break;
				continue;
			}

			std::uint64_t take = 0;
			IMFMediaBuffer* buf = nullptr;
			if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf)
			{
				BYTE* data = nullptr;
				DWORD len = 0;
				if (SUCCEEDED(buf->Lock(&data, nullptr, &len)) && data && len)
				{
					const auto* src = reinterpret_cast<const float*>(data);
					const std::uint64_t src_frames =
						static_cast<std::uint64_t>(len / sizeof(float)) /
						static_cast<std::uint64_t>(src_channels);
					take = std::min<std::uint64_t>(src_frames, frames - written);
					if (take > 0)
					{
						float* dst = out + written * 2;
						if (src_channels == 2)
						{
							std::memcpy(dst, src,
								static_cast<std::size_t>(take) * 2 * sizeof(float));
						}
						else if (src_channels == 1)
						{
							for (std::uint64_t i = 0; i < take; ++i)
							{
								dst[i * 2] = src[i];
								dst[i * 2 + 1] = src[i];
							}
						}
						else
						{
							for (std::uint64_t i = 0; i < take; ++i)
							{
								dst[i * 2] = src[i * src_channels];
								dst[i * 2 + 1] = src[i * src_channels + 1];
							}
						}
						written += take;
					}
					buf->Unlock();
				}
				buf->Release();
			}
			sample->Release();
			stall = take > 0 ? 0 : stall + 1;
			if (stall > 64)
				break;
		}
		return written;
	}

	// Opus 直接让 opusfile 写交错立体声，跳过下面的声道转换。
	if (kind_ == Kind::Opus)
	{
		auto* handle = static_cast<OpusHandle*>(file_);
		const std::uint64_t max_frames =
			static_cast<std::uint64_t>(std::numeric_limits<int>::max() / 2);
		const int want = static_cast<int>(std::min(frames, max_frames));
		const int got = op_read_float_stereo(handle->of, out, want * 2);
		return got > 0 ? static_cast<std::uint64_t>(got) : 0;
	}

	scratch_.resize(static_cast<std::size_t>(frames) * static_cast<std::size_t>(channels_));
	std::uint64_t got = 0;
	switch (kind_)
	{
	case Kind::Wav:
		got = drwav_read_pcm_frames_f32(static_cast<drwav*>(file_), frames, scratch_.data());
		break;
	case Kind::Mp3:
		got = drmp3_read_pcm_frames_f32(static_cast<drmp3*>(file_), frames, scratch_.data());
		break;
	case Kind::Flac:
		got = drflac_read_pcm_frames_f32(static_cast<drflac*>(file_), frames, scratch_.data());
		break;
	case Kind::Ogg:
	{
		// 返回的是「每声道样本数」，即帧数；num_floats 是总共要写的 float 数。
		const std::size_t cap = std::min<std::size_t>(
			scratch_.size(), static_cast<std::size_t>(std::numeric_limits<int>::max()));
		auto* handle = static_cast<OggHandle*>(file_);
		const int n = stb_vorbis_get_samples_float_interleaved(
			handle->decoder, channels_, scratch_.data(), static_cast<int>(cap));
		got = n > 0 ? static_cast<std::uint64_t>(n) : 0;
		break;
	}
	case Kind::None:
	case Kind::Opus:             // 已在函数开头单独处理
	case Kind::MediaFoundation:  // 已在函数开头单独处理
		return 0;
	}

	// MP3 真 gapless 裁剪：开头丢编码延迟帧、结尾不外送编码填充。
	// 只有 MP3 会置位 start/end_trim_，其它格式零开销跳过。
	if (got > 0 && (start_trim_ || end_trim_))
	{
		raw_pos_ += got;
		if (trim_skip_ > 0)
		{
			const std::uint64_t drop = std::min<std::uint64_t>(trim_skip_, got);
			if (drop < got)
			{
				std::memmove(scratch_.data(),
					scratch_.data() + static_cast<std::size_t>(drop) * channels_,
					static_cast<std::size_t>((got - drop) * channels_ * sizeof(float)));
			}
			got -= drop;
			trim_skip_ -= drop;
		}
		if (end_trim_ > 0 && total_raw_ > 0)
		{
			const std::uint64_t boundary = total_raw_ - end_trim_;
			if (raw_pos_ > boundary)
				got -= std::min<std::uint64_t>(raw_pos_ - boundary, got);
		}
		if (got == 0)
			return 0;   // 本批全落在裁剪区（防御）
	}

	if (got == 0)
		return 0;

	const float* src = scratch_.data();
	if (channels_ == 1)
	{
		for (std::uint64_t i = 0; i < got; ++i)
		{
			out[i * 2] = src[i];
			out[i * 2 + 1] = src[i];
		}
	}
	else if (channels_ == 2)
	{
		std::memcpy(out, src, static_cast<std::size_t>(got) * 2 * sizeof(float));
	}
	else
	{
		// 多声道源取前两个声道；后续可替换为规范下混。
		for (std::uint64_t i = 0; i < got; ++i)
		{
			out[i * 2] = src[i * static_cast<std::size_t>(channels_)];
			out[i * 2 + 1] = src[i * static_cast<std::size_t>(channels_) + 1];
		}
	}
	return got;
}

bool Decoder::seek(std::uint64_t frame)
{
	if (!is_open())
		return false;
	if (total_frames_ > 0 && frame > total_frames_)
		frame = total_frames_;

	// 缓存命中：seek 只是游标赋值，O(1)，不再重解码/重放事件。
	if (pcm_cache_.valid())
		return pcm_cache_.seek(frame);

	switch (kind_)
	{
	case Kind::Wav:
		return drwav_seek_to_pcm_frame(static_cast<drwav*>(file_), frame) != 0;
	case Kind::Mp3:
	{
		// 引擎帧域是裁剪后的；dr_mp3 的帧域含编码延迟，定位时补回。
		std::uint64_t raw = frame + start_trim_;
		if (total_raw_ > 0)
			raw = std::min<std::uint64_t>(raw, total_raw_);
		const int ok = drmp3_seek_to_pcm_frame(static_cast<drmp3*>(file_),
			static_cast<drmp3_uint64>(raw));
		if (ok)
		{
			raw_pos_ = raw;
			trim_skip_ = 0;   // 已显式定位，开头无需再裁
		}
		return ok != 0;
	}
	case Kind::Flac:
		return drflac_seek_to_pcm_frame(static_cast<drflac*>(file_), frame) != 0;
	case Kind::Ogg:
	{
		const auto capped = std::min<std::uint64_t>(
			frame, static_cast<std::uint64_t>(std::numeric_limits<unsigned int>::max()));
		auto* handle = static_cast<OggHandle*>(file_);
		return stb_vorbis_seek(handle->decoder, static_cast<unsigned int>(capped)) != 0;
	}
	case Kind::Opus:
	{
		auto* handle = static_cast<OpusHandle*>(file_);
		return op_pcm_seek(handle->of, static_cast<opus_int64>(frame)) == 0;
	}
	case Kind::MediaFoundation:
	{
		// MF 按时间 seek（100ns 单位），精度受关键帧粒度影响；位置统计
		// 由引擎按实际解码帧数累计，内部自洽。
		auto* h = static_cast<MfHandle*>(file_);
		if (!h || !h->reader || sample_rate_ <= 0)
			return false;
		PROPVARIANT pos{};
		pos.vt = VT_I8;
		pos.hVal.QuadPart = static_cast<LONGLONG>(
			static_cast<std::uint64_t>(frame) * 10'000'000ULL /
			static_cast<std::uint64_t>(sample_rate_));
		const HRESULT hr = h->reader->SetCurrentPosition(GUID_NULL, pos);
		PropVariantClear(&pos);
		return SUCCEEDED(hr);
	}
	case Kind::Midi:
	{
		auto* midi = static_cast<MidiHandle*>(file_);
		return midi && midi->renderer && midi->renderer->seek(frame);
	}
	case Kind::None:
		return false;
	}
	return false;
}

} // namespace music::audio
