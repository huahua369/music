#include "PlayQueue.h"

#include <algorithm>
#include <utility>

namespace music::playback {

std::string title_from_path(const std::string& path)
{
	const std::size_t slash = path.find_last_of("/\\");
	std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
	const std::size_t dot = name.find_last_of('.');
	if (dot != std::string::npos && dot > 0)
		name.resize(dot);
	return name;
}

void PlayQueue::add(std::string path)
{
	Track track;
	track.title = title_from_path(path);
	track.path = std::move(path);
	tracks_.push_back(std::move(track));
	++revision_;
	reset_shuffle();
}

void PlayQueue::insert(std::size_t index, std::string path)
{
	Track track;
	track.title = title_from_path(path);
	track.path = std::move(path);
	if (index > tracks_.size())
		index = tracks_.size();
	tracks_.insert(tracks_.begin() + static_cast<std::ptrdiff_t>(index), std::move(track));
	if (current_ != npos && index <= current_)
		++current_;
	++revision_;
	reset_shuffle();
}

bool PlayQueue::remove(std::size_t index)
{
	if (index >= tracks_.size())
		return false;
	tracks_.erase(tracks_.begin() + static_cast<std::ptrdiff_t>(index));
	if (current_ != npos)
	{
		if (index < current_)
			--current_;
		else if (index == current_ && current_ >= tracks_.size())
			current_ = tracks_.empty() ? npos : tracks_.size() - 1;
	}
	++revision_;
	reset_shuffle();
	return true;
}

bool PlayQueue::move(std::size_t from, std::size_t to)
{
	if (from >= tracks_.size())
		return false;
	if (to >= tracks_.size())
		to = tracks_.size() - 1;
	if (from == to)
		return false;

	Track track = std::move(tracks_[from]);
	tracks_.erase(tracks_.begin() + static_cast<std::ptrdiff_t>(from));
	tracks_.insert(tracks_.begin() + static_cast<std::ptrdiff_t>(to),
		std::move(track));

	if (current_ != npos)
	{
		if (current_ == from)
			current_ = to;
		else if (from < current_ && to >= current_)
			--current_;          // 原来的当前位置向前补一位
		else if (from > current_ && to <= current_)
			++current_;          // 目标插到了当前位置之前
	}
	++revision_;
	reset_shuffle();
	return true;
}

void PlayQueue::replace_path(const std::string& old_path,
	const std::string& new_path)
{
	if (old_path.empty() || new_path.empty() || old_path == new_path)
		return;
	const std::string title = title_from_path(new_path);
	for (Track& track : tracks_)
	{
		if (track.path != old_path)
			continue;
		track.path = new_path;
		track.title = title;
	}
}

void PlayQueue::clear()
{
	if (tracks_.empty() && current_ == npos)
		return;
	tracks_.clear();
	current_ = npos;
	++revision_;
	reset_shuffle();
}

const Track* PlayQueue::current() const
{
	return current_ < tracks_.size() ? &tracks_[current_] : nullptr;
}

void PlayQueue::set_current(std::size_t index)
{
	current_ = index < tracks_.size() ? index : npos;
	reset_shuffle();
}

bool PlayQueue::next()
{
	if (tracks_.empty())
		return false;
	if (current_ == npos)
	{
		current_ = 0;
		return true;
	}
	if (current_ + 1 >= tracks_.size())
		return false;
	++current_;
	return true;
}

bool PlayQueue::previous()
{
	if (tracks_.empty())
		return false;
	if (current_ == npos)
	{
		current_ = 0;
		return true;
	}
	if (current_ == 0)
		return false;
	--current_;
	return true;
}

void PlayQueue::reset_shuffle()
{
	shuffle_history_.clear();
	shuffle_played_.assign(tracks_.size(), 0);
	if (current_ != npos && current_ < tracks_.size())
		shuffle_played_[current_] = 1;
}

bool PlayQueue::next_shuffle(bool repeat_all)
{
	if (tracks_.empty())
		return false;
	if (shuffle_played_.size() != tracks_.size())
	{
		// 队列被外部改动（未走 add/insert/remove）时的兜底。
		shuffle_history_.clear();
		shuffle_played_.assign(tracks_.size(), 0);
		if (current_ != npos && current_ < tracks_.size())
			shuffle_played_[current_] = 1;
	}

	std::vector<std::size_t> candidates;
	candidates.reserve(tracks_.size());
	for (std::size_t i = 0; i < tracks_.size(); ++i)
		if (!shuffle_played_[i])
			candidates.push_back(i);
	if (candidates.empty())
	{
		if (!repeat_all)
			return false;   // 一轮放完，不重复
		// 开启新一轮：保留历史（上一首仍可回退），但重新允许所有曲目，
		// 并标记当前曲目避免连续两轮撞同一首。
		shuffle_played_.assign(tracks_.size(), 0);
		if (current_ != npos && current_ < tracks_.size())
			shuffle_played_[current_] = 1;
		for (std::size_t i = 0; i < tracks_.size(); ++i)
			if (!shuffle_played_[i])
				candidates.push_back(i);
		if (candidates.empty())
			return false;   // 队列只有一首
	}

	if (current_ != npos && current_ < tracks_.size())
		shuffle_history_.push_back(current_);
	std::uniform_int_distribution<std::size_t> dist(0, candidates.size() - 1);
	const std::size_t pick = candidates[dist(rng_)];
	shuffle_played_[pick] = 1;
	current_ = pick;
	return true;
}

bool PlayQueue::previous_shuffle()
{
	if (shuffle_history_.empty())
		return false;
	const std::size_t previous = shuffle_history_.back();
	shuffle_history_.pop_back();
	if (previous >= tracks_.size())
		return false;
	current_ = previous;
	return true;
}

} // namespace music::playback
