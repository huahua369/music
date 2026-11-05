#include "PlayQueue.h"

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
	return true;
}

void PlayQueue::clear()
{
	if (tracks_.empty() && current_ == npos)
		return;
	tracks_.clear();
	current_ = npos;
	++revision_;
}

const Track* PlayQueue::current() const
{
	return current_ < tracks_.size() ? &tracks_[current_] : nullptr;
}

void PlayQueue::set_current(std::size_t index)
{
	current_ = index < tracks_.size() ? index : npos;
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

} // namespace music::playback
