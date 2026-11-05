// 生成 assets/icons/app.ico（多尺寸，32bpp BGRA + AND 掩码）。
// 用法：music_icon_tool [输出路径]
// 图标绘制与运行时窗口图标共用 src/ui/AppIcon.h，两者永远一致。

#include "ui/AppIcon.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace {

void put16(std::vector<std::uint8_t>& out, std::uint16_t v)
{
	out.push_back(static_cast<std::uint8_t>(v & 0xFF));
	out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
}

void put32(std::vector<std::uint8_t>& out, std::uint32_t v)
{
	out.push_back(static_cast<std::uint8_t>(v & 0xFF));
	out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
	out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFF));
	out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFF));
}

// 单帧：BITMAPINFOHEADER + 自下而上的 BGRA + 1bpp AND 掩码。
std::vector<std::uint8_t> make_frame(int size)
{
	const std::vector<std::uint8_t> rgba = music::ui::render_app_icon(size);

	const int mask_row = ((size + 31) / 32) * 4;
	const int mask_bytes = mask_row * size;
	const int pixel_bytes = size * size * 4;

	std::vector<std::uint8_t> frame;
	frame.reserve(40 + pixel_bytes + mask_bytes);

	// BITMAPINFOHEADER
	put32(frame, 40);                    // biSize
	put32(frame, static_cast<std::uint32_t>(size));   // biWidth
	put32(frame, static_cast<std::uint32_t>(size * 2)); // biHeight：XOR + AND
	put16(frame, 1);                     // biPlanes
	put16(frame, 32);                    // biBitCount
	put32(frame, 0);                     // BI_RGB
	put32(frame, static_cast<std::uint32_t>(pixel_bytes + mask_bytes));
	put32(frame, 0);                     // biXPelsPerMeter
	put32(frame, 0);                     // biYPelsPerMeter
	put32(frame, 0);                     // biClrUsed
	put32(frame, 0);                     // biClrImportant

	// 像素：BMP 是自下而上、BGRA 顺序；alpha 为 0 的像素同时置位 AND 掩码。
	std::vector<std::uint8_t> mask(static_cast<std::size_t>(mask_bytes), 0);
	for (int y = 0; y < size; ++y)
	{
		const int src_y = size - 1 - y; // 翻转成自下而上
		const std::uint8_t* row = rgba.data() +
			static_cast<std::size_t>(src_y) * size * 4;
		for (int x = 0; x < size; ++x)
		{
			const std::uint8_t* p = row + x * 4;
			frame.push_back(p[2]); // B
			frame.push_back(p[1]); // G
			frame.push_back(p[0]); // R
			frame.push_back(p[3]); // A
			if (p[3] < 128)
			{
				// 掩码位为 1 表示「透明」
				mask[static_cast<std::size_t>(y) * mask_row + x / 8] |=
					static_cast<std::uint8_t>(0x80 >> (x % 8));
			}
		}
	}
	frame.insert(frame.end(), mask.begin(), mask.end());
	return frame;
}

} // namespace

int main(int argc, char** argv)
{
	const std::string path = argc >= 2 ? argv[1] : "assets/icons/app.ico";
	const int sizes[] = { 16, 24, 32, 48, 64, 128, 256 };
	const int count = static_cast<int>(sizeof(sizes) / sizeof(sizes[0]));

	std::vector<std::vector<std::uint8_t>> frames;
	frames.reserve(static_cast<std::size_t>(count));
	for (int i = 0; i < count; ++i)
		frames.push_back(make_frame(sizes[i]));

	std::vector<std::uint8_t> ico;
	// ICONDIR
	put16(ico, 0);
	put16(ico, 1); // 1 = icon
	put16(ico, static_cast<std::uint16_t>(count));

	std::uint32_t offset = 6 + 16 * static_cast<std::uint32_t>(count);
	for (int i = 0; i < count; ++i)
	{
		const int s = sizes[i];
		ico.push_back(static_cast<std::uint8_t>(s >= 256 ? 0 : s)); // 256 记作 0
		ico.push_back(static_cast<std::uint8_t>(s >= 256 ? 0 : s));
		ico.push_back(0); // colorCount
		ico.push_back(0); // reserved
		put16(ico, 1);    // planes
		put16(ico, 32);   // bitCount
		put32(ico, static_cast<std::uint32_t>(frames[i].size()));
		put32(ico, offset);
		offset += static_cast<std::uint32_t>(frames[i].size());
	}
	for (const auto& f : frames)
		ico.insert(ico.end(), f.begin(), f.end());

	// 目录不存在时先创建
	const std::filesystem::path out_path(path);
	if (out_path.has_parent_path())
		std::filesystem::create_directories(out_path.parent_path());

	FILE* f = std::fopen(path.c_str(), "wb");
	if (!f)
	{
		std::fprintf(stderr, "无法写入 %s\n", path.c_str());
		return 1;
	}
	std::fwrite(ico.data(), 1, ico.size(), f);
	std::fclose(f);

	std::printf("已生成 %s（%d 帧，%.1f KB）\n", path.c_str(), count,
		static_cast<double>(ico.size()) / 1024.0);
	return 0;
}
