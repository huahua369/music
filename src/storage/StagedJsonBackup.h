#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

#include <SDL3/SDL_timer.h>

namespace music::storage {
namespace fs = std::filesystem;

enum class BackupCandidate { Unusable, Valid, Future, Unavailable };

// 同卷发布；只清理本次独占目录内的暂存文件，不碰原主或原备份。
class StagedJsonBackup {
public:
	StagedJsonBackup() = default;
	StagedJsonBackup(const StagedJsonBackup&) = delete;
	StagedJsonBackup& operator=(const StagedJsonBackup&) = delete;

	template<class Classify>
	bool may_replace_primary(const fs::path& primary, const fs::path& backup, Classify classify)
	{
		try
		{
			std::error_code ec;
			const auto status = fs::status(primary, ec);
			if (status.type() == fs::file_type::not_found || (!ec && !fs::is_regular_file(status)))
				return true;
			if (!ec)
			{
				const auto nonce = static_cast<std::uint32_t>(SDL_GetTicksNS());
				dir_ = backup.parent_path() / (".mb" + std::to_string(nonce));
				previous_ = dir_ / "previous.json";
				owns_dir_ = fs::create_directory(dir_, ec);
				if (owns_dir_ && fs::copy_file(primary, previous_, fs::copy_options::none, ec))
				{
					const auto candidate = classify(previous_);
					backup_ready_ = candidate == BackupCandidate::Valid;
					if (backup_ready_ || candidate == BackupCandidate::Future)
						return backup_ready_;
				}
			}
		}
		catch (...)
		{
			// 备份尽力而为，不阻止主文件保存。
		}
		// 无法核验暂存副本时，仍要保护能识别的新版主文件。
		const auto candidate = classify(primary);
		return candidate != BackupCandidate::Future && candidate != BackupCandidate::Unavailable;
	}

	// 必须在新主文件替换成功后调用。
	void publish_backup(const fs::path& backup) const noexcept
	{
		if (backup_ready_)
		{
			std::error_code ec;
			fs::rename(previous_, backup, ec);
		}
	}

	~StagedJsonBackup()
	{
		if (owns_dir_)
		{
			std::error_code ec;
			fs::remove(previous_, ec);
			fs::remove(dir_, ec);
		}
	}

private:
	fs::path dir_;
	fs::path previous_;
	bool owns_dir_ = false;
	bool backup_ready_ = false;
};

} // namespace music::storage
