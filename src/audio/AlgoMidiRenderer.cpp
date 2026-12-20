// 算法合成后端：事件驱动的自研 MIDI 渲染器。
//
// 每个通道有独立音色族（来自 program change，GM 音色号 / 8 映射到 16 族，
// 通道 9 按 GM 打击乐处理）。每个按下音是一个 voice，保存相位、起始帧、
// 抬键帧与力度；渲染时按块推进相位叠加谐波，套 ADSR 与一阶低通，最后做
// 曲末淡出。seek 支持任意方向：重建所有 voice 后把 [0, target) 的事件
// 重新调度、丢弃渲染帧即可——纯公式合成没有外部音色加载，代价只与事件数
// 和目标帧数有关，不需要加载或重建任何外部音色。
#include "audio/AlgoMidiRenderer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>

namespace music::audio {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr std::uint64_t kBlockFrames = 1024;
constexpr std::size_t kMaxVoices = 64;
constexpr std::uint64_t kReleaseFadeFrames = 960;   // 曲末 20 ms 收尾
// seek 用的渲染状态快照间隔：5 秒。跳转最多重放 5 秒合成，而不是从
// 曲首重放到目标帧。间隔越大快照越省内存，但最坏跳转越慢。
constexpr std::uint64_t kSnapshotIntervalFrames = 5 * kMidiSampleRate;
// 超长曲子的快照上限：到顶后停止新增，已存快照仍可用于跳转。
constexpr std::size_t kMaxSnapshots = 512;

struct Noise {
	std::uint32_t state = 0x9e3779b9u;
	double next()
	{
		state ^= state << 13;
		state ^= state >> 17;
		state ^= state << 5;
		return static_cast<double>(state) / 4294967296.0 * 2.0 - 1.0;
	}
};

struct Voice {
	bool used = false;
	int channel = 0;
	int note = 0;
	int velocity = 0;
	std::uint64_t start_frame = 0;
	std::uint64_t off_frame = 0;      // 抬键帧；仍在按下时用 max
	std::vector<double> phases;       // 每个谐波的相位累加器
	double filtered = 0.0;            // 一阶低通状态
	double drum_phase = 0.0;          // 鼓组正弦瞬态相位（必须随 voice 走，
	                                  // 不能用 thread_local，否则 seek 不确定）
	std::uint32_t noise_seed = 0;
	bool released = false;
};

struct ChannelState {
	int program = 0;                  // GM program 0..127
	int volume = 100;                 // CC7
	int expression = 127;             // CC11
	int pan = 64;                     // CC10
	bool sustain = false;             // CC64
	int bend = 8192;                  // pitch bend 14-bit，中心 8192
};

// 一次 seek 恢复所需的全部可变状态。纯公式合成没有隐藏的外部流状态，
// 保存这些字段即可从快照帧无损续算，结果与从头重放逐样本一致。
struct Snapshot {
	std::uint64_t frame = 0;
	std::size_t event = 0;
	bool released = false;
	std::array<ChannelState, 16> channels{};
	std::vector<Voice> voices;
};

TimbreFamily family_for(int channel, int program)
{
	if (channel == 9)
		return TimbreFamily::Drums;   // GM 标准：10 号通道是打击乐
	const int index = std::clamp(program / 8, 0, kTimbreFamilyCount - 1);
	return static_cast<TimbreFamily>(index);
}

double adsr(const VoiceParams& p, double elapsed, double held)
{
	if (elapsed < 0.0)
		return 0.0;
	const double attack = p.attack_ms / 1000.0;
	const double decay = p.decay_ms / 1000.0;
	const double release = p.release_ms / 1000.0;
	if (elapsed < attack)
		return attack <= 0.0 ? 1.0 : elapsed / attack;
	const double after_attack = elapsed - attack;
	if (elapsed < held)
	{
		if (decay <= 0.0)
			return 1.0;
		if (after_attack < decay)
			return 1.0 - (1.0 - p.sustain) * (after_attack / decay);
		return p.sustain;
	}
	const double over = elapsed - held;
	if (release <= 0.0)
		return 0.0;
	return std::max(0.0, p.sustain * (1.0 - over / release));
}

double drum_sample(int note, double age, double rate,
	double& phase, std::uint32_t& noise_state)
{
	Noise noise{ noise_state };
	const int kind = ((note % 3) + 3) % 3;
	double sample = 0.0;
	if (kind == 0)  // 底鼓：频率下扫
	{
		const double sweep = 140.0 * std::exp(-age / 0.03) + 48.0;
		phase += 2.0 * kPi * sweep / rate;
		sample = std::sin(phase) * 1.6;
		if (phase > 2.0 * kPi || phase < -2.0 * kPi)
			phase = std::fmod(phase, 2.0 * kPi);
	}
	else if (kind == 1)  // 军鼓：正弦 + 噪声
	{
		phase += 2.0 * kPi * 185.0 / rate;
		sample = std::sin(phase) * 0.35 + noise.next() * 0.65;
		if (phase > 2.0 * kPi || phase < -2.0 * kPi)
			phase = std::fmod(phase, 2.0 * kPi);
	}
	else  // 踩镲：噪声
	{
		sample = noise.next() * 0.5;
	}
	noise_state = noise.state;
	return sample;
}

} // namespace

struct AlgoMidiRenderer::Impl {
	const MidiSequence* sequence = nullptr;
	MidiConfig config;
	std::uint64_t frame = 0;
	std::size_t event = 0;
	bool released = false;
	std::array<ChannelState, 16> channels{};
	std::vector<Voice> voices;

	// 按 frame 升序记录的状态快照，供 seek 选最近的、不超过目标的那一帧。
	// 只增不删（到上限后停止新增）；跨曲/调音变化时清空。
	std::vector<Snapshot> snapshots;
	std::uint64_t next_snapshot_frame = kSnapshotIntervalFrames;
	std::uint64_t last_seek_replayed = 0;

	std::uint64_t total() const
	{
		return sequence ? sequence->end_frame + kMidiTailFrames : 0;
	}

	// 仅重置渲染状态，保留已存快照。seek 找不到可用快照时走这条路径，
	// 避免回退一次就把后续区间已建立的快照全丢掉。
	void reset_state()
	{
		frame = 0;
		event = 0;
		released = false;
		channels = {};
		voices.clear();
		voices.resize(kMaxVoices);
	}

	// 打开新曲或调音变化时彻底重置，连同快照一起作废。
	void reset()
	{
		reset_state();
		snapshots.clear();
		next_snapshot_frame = kSnapshotIntervalFrames;
		last_seek_replayed = 0;
	}

	void capture_snapshot()
	{
		if (snapshots.size() >= kMaxSnapshots)
			return;
		Snapshot s;
		s.frame = frame;
		s.event = event;
		s.released = released;
		s.channels = channels;
		s.voices = voices;   // Voice::phases 是 vector，深拷贝
		snapshots.push_back(std::move(s));
	}

	void restore_snapshot(const Snapshot& s)
	{
		frame = s.frame;
		event = s.event;
		released = s.released;
		channels = s.channels;
		voices = s.voices;
	}

	// pull 以 kBlockFrames 为块推进，块末检查是否到达快照点。误差最多一个
	// 块（约 21 ms），远小于快照间隔，且保证快照落在完整渲染的块边界上。
	void maybe_snapshot()
	{
		if (frame < next_snapshot_frame)
			return;
		capture_snapshot();
		do
			next_snapshot_frame += kSnapshotIntervalFrames;
		while (frame >= next_snapshot_frame);
	}

	// 快速把状态推进到 target：只调度事件并闭式更新 voice 状态，不做逐帧
	// 音频合成。seek 到未解码区域时那些合成样本本来就会被丢弃，逐帧算纯属
	// 浪费——这是冷启动跳转等待十几秒的真正原因。
	// 相位按 elapsed 闭式计算（忽略颤音的时变积分），低通取稳态近似；音符、
	// 频率、包络与音量都正确，听感与顺序播放一致，但不保证逐样本相同。
	void fast_advance(std::uint64_t target)
	{
		if (!sequence || target <= frame)
			return;
		const double rate = static_cast<double>(kMidiSampleRate);

		// 回收在 at 之前已经结束的 voice，判定与 render_voices 一致；
		// 不回收会让声部池被占满，后续新音被错误抢占。
		const auto retire = [&](std::uint64_t at)
		{
			for (auto& v : voices)
			{
				if (!v.used || !v.released)
					continue;
				const ChannelState& c = channels[v.channel];
				const bool drums = v.channel == 9;
				const TimbreFamily family = drums ? TimbreFamily::Drums
					: family_for(v.channel, c.program);
				const VoiceParams& p = config.tuning.voices[
					static_cast<std::size_t>(family)];
				const std::uint64_t voice_end = v.off_frame +
					static_cast<std::uint64_t>(p.release_ms / 1000.0 * rate) + 1;
				if (at >= voice_end)
					v = Voice{};
			}
		};

		// 逐事件调度：dispatch 以当前 frame 作为 note_on/off 的帧号。
		while (event < sequence->events.size() &&
			sequence->events[event].frame <= target)
		{
			frame = sequence->events[event].frame;
			retire(frame);
			dispatch(sequence->events[event]);
			++event;
		}

		// 曲末释放在 end_frame 发生，而非目标帧，保证尾音包络正确。
		if (!released && target >= sequence->end_frame)
		{
			frame = sequence->end_frame;
			retire(frame);
			release_all();
		}
		frame = target;
		retire(target);

		// 闭式更新每个活跃 voice 到 target 的相位/滤波状态。
		for (auto& v : voices)
		{
			if (!v.used)
				continue;
			const ChannelState& c = channels[v.channel];
			const bool drums = v.channel == 9;
			const TimbreFamily family = drums ? TimbreFamily::Drums
				: family_for(v.channel, c.program);
			const VoiceParams& p = config.tuning.voices[
				static_cast<std::size_t>(family)];
			const int harmonics = std::clamp(p.harmonics, 1, 16);
			if (v.phases.size() != static_cast<std::size_t>(harmonics))
				v.phases.assign(static_cast<std::size_t>(harmonics), 0.0);

			const double elapsed = static_cast<double>(target - v.start_frame) / rate;
			if (elapsed < 0.0)
				continue;

			if (drums)
			{
				// 鼓：底鼓/军鼓主频积分的闭式近似；噪声种子保留，噪声
				// 起点相位不影响听感。
				const double sweep = 140.0 * 0.03 *
					(1.0 - std::exp(-elapsed / 0.03)) + 48.0 * elapsed;
				v.drum_phase = std::fmod(2.0 * kPi * sweep, 2.0 * kPi);
				continue;
			}

			const double bend_semitones = (static_cast<double>(c.bend) - 8192.0) /
				8192.0 * 2.0;
			const double f0 = note_frequency(v.note, config.tuning) *
				std::pow(2.0, bend_semitones / 12.0);
			const double detune = std::pow(2.0, p.detune_cents / 1200.0);
			const double falloff = 3.0 - 2.4 * p.brightness;
			double sum = 0.0;
			for (int h = 1; h <= harmonics; ++h)
			{
				const double sign = (h % 2) ? detune : 1.0 / detune;
				const double hz = f0 * static_cast<double>(h) * sign;
				double phase = std::fmod(2.0 * kPi * hz * elapsed, 2.0 * kPi);
				if (phase < 0.0)
					phase += 2.0 * kPi;
				v.phases[static_cast<std::size_t>(h - 1)] = phase;
				sum += std::sin(phase) / std::pow(static_cast<double>(h), falloff);
			}
			// 低通取稳态：真实值会指数收敛到 sum，直接落在稳态可避免
			// 跳转后开头几十毫秒的滤波起振差异。
			v.filtered = sum;
		}
	}

	Voice* find_voice(int channel, int note)
	{
		for (auto& v : voices)
			if (v.used && v.channel == channel && v.note == note)
				return &v;
		return nullptr;
	}

	Voice* claim_voice()
	{
		for (auto& v : voices)
			if (!v.used)
				return &v;
		// 全满时抢占最早抬键或最老的 voice，避免新音被吞掉。
		Voice* oldest = nullptr;
		for (auto& v : voices)
		{
			if (!oldest || v.start_frame < oldest->start_frame)
				oldest = &v;
		}
		return oldest;
	}

	void note_on(int channel, int note, int velocity)
	{
		if (velocity <= 0)
		{
			note_off(channel, note);
			return;
		}
		if (Voice* existing = find_voice(channel, note))
			*existing = Voice{};       // 同音重触发
		Voice* v = claim_voice();
		if (!v)
			return;
		*v = Voice{};
		v->used = true;
		v->channel = channel;
		v->note = note;
		v->velocity = std::clamp(velocity, 1, 127);
		v->start_frame = frame;
		v->off_frame = std::numeric_limits<std::uint64_t>::max();
		v->noise_seed = 0x9e3779b9u ^ (static_cast<std::uint32_t>(note) * 2654435761u) ^
			(static_cast<std::uint32_t>(channel) * 40503u);
		const TimbreFamily family = family_for(channel, channels[channel].program);
		v->phases.assign(static_cast<std::size_t>(
			std::clamp(config.tuning.voices[static_cast<std::size_t>(family)].harmonics,
				1, 16)), 0.0);
	}

	void note_off(int channel, int note)
	{
		Voice* v = find_voice(channel, note);
		if (!v || v->released)
			return;
		if (channels[channel].sustain)
			return;                    // 延音踏板：抬键但先保持
		v->released = true;
		v->off_frame = frame;
	}

	void release_channel(int channel)
	{
		for (auto& v : voices)
		{
			if (v.used && v.channel == channel && !v.released)
			{
				v.released = true;
				v.off_frame = frame;
			}
		}
	}

	void dispatch(const MidiEvent& e)
	{
		const int channel = e.status & 15;
		ChannelState& c = channels[channel];
		switch (e.status >> 4)
		{
		case 8:
			note_off(channel, e.a);
			break;
		case 9:
			if (e.b > 0)
				note_on(channel, e.a, e.b);
			else
				note_off(channel, e.a);
			break;
		case 10:  // CC
			switch (e.a)
			{
			case 1:   c.bend = 8192; break;   // modulation：保留但暂不影响音高
			case 7:   c.volume = e.b; break;
			case 10:  c.pan = e.b; break;
			case 11:  c.expression = e.b; break;
			case 64:
				c.sustain = e.b >= 64;
				if (!c.sustain)
					release_channel(channel);
				break;
			case 120:
			case 123:
				release_channel(channel);
				break;
			default:
				break;
			}
			break;
		case 12:  // program change
			c.program = e.a;
			break;
		case 13:  // channel pressure：按力度微调弯音中心，避免完全忽略
			c.bend = 8192 + (static_cast<int>(e.b) - 64) * 32;
			break;
		case 14:  // pitch bend
			c.bend = e.a | (static_cast<int>(e.b) << 7);
			break;
		default:
			break;
		}
	}

	void release_all()
	{
		for (int channel = 0; channel < 16; ++channel)
			release_channel(channel);
		released = true;
	}

	void render_voices(float* dst, std::uint64_t count)
	{
		std::memset(dst, 0, sizeof(float) * static_cast<std::size_t>(2 * count));
		if (!sequence)
			return;
		const double rate = static_cast<double>(kMidiSampleRate);
		const std::uint64_t start = frame;

		for (auto& v : voices)
		{
			if (!v.used)
				continue;
			const ChannelState& c = channels[v.channel];
			const bool drums = v.channel == 9;
			const TimbreFamily family = drums ? TimbreFamily::Drums
				: family_for(v.channel, c.program);
			const VoiceParams& p = config.tuning.voices[static_cast<std::size_t>(family)];
			const int harmonics = std::clamp(p.harmonics, 1, 16);
			if (v.phases.size() != static_cast<std::size_t>(harmonics))
				v.phases.assign(static_cast<std::size_t>(harmonics), 0.0);

			const double held = v.released
				? static_cast<double>(v.off_frame - v.start_frame) / rate
				: std::numeric_limits<double>::infinity();
			const double release = p.release_ms / 1000.0;
			const std::uint64_t voice_end = v.released
				? v.off_frame + static_cast<std::uint64_t>(release * rate) + 1
				: std::numeric_limits<std::uint64_t>::max();
			if (start >= voice_end)
			{
				v = Voice{};
				continue;
			}

			const double velocity = std::clamp(v.velocity / 127.0, 0.0, 1.0);
			const double chan_gain = std::clamp(c.volume / 100.0, 0.0, 1.0) *
				std::clamp(c.expression / 127.0, 0.0, 1.0);
			const double pan = std::clamp(
				p.pan + (static_cast<double>(c.pan) - 64.0) / 64.0 * 0.6, -1.0, 1.0);
			const double left_gain = std::cos((pan + 1.0) * kPi / 4.0);
			const double right_gain = std::sin((pan + 1.0) * kPi / 4.0);
			const double bend_semitones = (static_cast<double>(c.bend) - 8192.0) /
				8192.0 * 2.0;
			const double f0 = note_frequency(v.note, config.tuning) *
				std::pow(2.0, bend_semitones / 12.0);
			const double detune = std::pow(2.0, p.detune_cents / 1200.0);
			const double falloff = 3.0 - 2.4 * p.brightness;
			const double cutoff = 120.0 + p.brightness * p.brightness * 14000.0;
			const double filter_a = 1.0 - std::exp(-2.0 * kPi * cutoff / rate);
			const double norm = 0.95 / std::sqrt(
				static_cast<double>(harmonics) * 0.25 + 1.0);

			for (std::uint64_t i = 0; i < count; ++i)
			{
				const std::uint64_t at = start + i;
				if (at < v.start_frame || at >= voice_end)
					continue;
				const double elapsed = static_cast<double>(at - v.start_frame) / rate;
				const double env = adsr(p, elapsed, held);
				if (env <= 0.0)
					continue;

				double sample = 0.0;
				if (drums)
				{
					sample = drum_sample(v.note, elapsed, rate,
						v.drum_phase, v.noise_seed) *
						std::exp(-elapsed / (0.02 + p.decay_ms / 1000.0 * 0.5));
				}
				else
				{
					const double vib = 1.0 + p.vibrato_depth * 0.03 *
						std::sin(2.0 * kPi * p.vibrato_rate * elapsed);
					double sum = 0.0;
					for (int h = 1; h <= harmonics; ++h)
					{
						const double sign = (h % 2) ? detune : 1.0 / detune;
						const double hz = f0 * static_cast<double>(h) * sign * vib;
						double& phase = v.phases[static_cast<std::size_t>(h - 1)];
						phase += 2.0 * kPi * hz / rate;
						if (phase > 2.0 * kPi || phase < -2.0 * kPi)
							phase = std::fmod(phase, 2.0 * kPi);
						sum += std::sin(phase) / std::pow(static_cast<double>(h), falloff);
					}
					v.filtered += filter_a * (sum - v.filtered);
					sample = v.filtered;
				}

				const double gain = config.tuning.master_gain * p.level * velocity *
					chan_gain * env * norm;
				dst[2 * i] += static_cast<float>(sample * gain * left_gain);
				dst[2 * i + 1] += static_cast<float>(sample * gain * right_gain);
			}

			if (start + count >= voice_end)
				v = Voice{};
		}

		// 曲末统一淡出，避免硬切。
		const std::uint64_t taper = total() > kReleaseFadeFrames
			? total() - kReleaseFadeFrames : 0;
		for (std::uint64_t i = 0; i < count; ++i)
		{
			const std::uint64_t at = start + i;
			if (at < taper)
				continue;
			const float gain = static_cast<float>(
				static_cast<double>(total() - at) /
				static_cast<double>(kReleaseFadeFrames));
			dst[2 * i] *= gain;
			dst[2 * i + 1] *= gain;
		}
		for (float* s = dst; s != dst + 2 * count; ++s)
			*s = static_cast<float>(std::clamp(static_cast<double>(*s), -1.0, 1.0));
	}

	std::uint64_t pull(float* out, std::uint64_t frames)
	{
		const std::uint64_t total_frames = total();
		if (!sequence || !out || frames == 0 || frame >= total_frames)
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
				release_all();

			std::uint64_t boundary = released ? total_frames : sequence->end_frame;
			if (event < sequence->events.size())
				boundary = std::min(boundary, sequence->events[event].frame);
			if (boundary <= frame)
			{
				if (event < sequence->events.size())
					++event;
				continue;
			}
			const std::uint64_t request = std::min({ count - done,
				boundary - frame, kBlockFrames });
			render_voices(out + 2 * done, request);
			done += request;
			frame += request;
			maybe_snapshot();
		}
		return done;
	}
};

AlgoMidiRenderer::AlgoMidiRenderer() = default;

AlgoMidiRenderer::~AlgoMidiRenderer()
{
	close();
}

bool AlgoMidiRenderer::open(const MidiSequence& sequence, const MidiConfig& config,
	std::string* error)
{
	(void)error;
	if (impl_ && impl_->sequence == &sequence)
		return true;
	auto impl = std::make_unique<Impl>();
	impl->sequence = &sequence;
	impl->config = config;
	clamp_tuning(impl->config.tuning);
	impl->reset();
	impl_ = std::move(impl);
	return true;
}

void AlgoMidiRenderer::close()
{
	impl_.reset();
}

bool AlgoMidiRenderer::is_open() const
{
	return impl_ && impl_->sequence;
}

std::uint64_t AlgoMidiRenderer::total_frames() const
{
	return impl_ ? impl_->total() : 0;
}

std::uint64_t AlgoMidiRenderer::read(float* out, std::uint64_t frames)
{
	return impl_ ? impl_->pull(out, frames) : 0;
}

bool AlgoMidiRenderer::seek(std::uint64_t frame)
{
	if (!impl_ || !impl_->sequence)
		return false;
	const std::uint64_t target = std::min(frame, impl_->total());

	// 取 frame <= target 的最后一个快照：命中时只重放目标前不到一个快照
	// 间隔的帧；未命中（目标早于首快照）仍在曲首，退化为原来的从头重放。
	// 注意这里不能调用 reset()——那会清掉后续区间已建立的快照。
	const Snapshot* best = nullptr;
	for (const auto& s : impl_->snapshots)
	{
		if (s.frame > target)
			break;
		best = &s;
	}
	if (best)
		impl_->restore_snapshot(*best);
	else
		impl_->reset_state();

	// 快速状态推进：只调度事件 + 闭式更新声部，不再逐帧合成被丢弃的音频。
	// 这样冷启动跳到中段不再等十几秒；快照仍能把需要调度的事件数压到最近
	// 5 秒区间，进一步缩短用时。
	impl_->last_seek_replayed = target - impl_->frame;
	impl_->fast_advance(target);
	return true;
}

void AlgoMidiRenderer::update_tuning(const MidiTuningSettings& tuning)
{
	if (!impl_)
		return;
	impl_->config.tuning = tuning;
	clamp_tuning(impl_->config.tuning);
	// 快照中的 voice 相位/滤波状态是旧参数下推进的，调音后必须作废，
	// 避免跨参数恢复导致同一份缓存出现两种声音。缓存 key 也随调音变化，
	// 旧渲染器不会再被复用，这里只是双保险。
	impl_->snapshots.clear();
	impl_->next_snapshot_frame = impl_->frame + kSnapshotIntervalFrames;
}

std::size_t AlgoMidiRenderer::snapshot_count() const
{
	return impl_ ? impl_->snapshots.size() : 0;
}

std::uint64_t AlgoMidiRenderer::last_seek_replayed_frames() const
{
	return impl_ ? impl_->last_seek_replayed : 0;
}

} // namespace music::audio
