#!/usr/bin/env bash
# 收集第三方许可证全文（发布合规用）。
#
# vcpkg 给每个包在 share/<pkg>/copyright 放了该包的实际许可文本，静态链接
# 进 exe 的库都必须随分发包附上这些文本。TagLib 是 LGPL-2.1-only OR MPL-1.1
# 双许可，MPL 分支单独放在 COPYING.MPL 里，两份都要带上。
#
# 用法：bash tools/collect-licenses.sh [vcpkg 安装根] [输出目录]
# 默认从 out/vcpkg_installed/x64-windows-static 读到 dist/LICENSES/。
# 输出目录已被 .gitignore 忽略：许可证是发布产物，不进版本库。
set -euo pipefail

install_root="${1:-out/vcpkg_installed/x64-windows-static}"
dist_dir="${2:-dist/LICENSES}"

share_dir="$install_root/share"
if [[ ! -d "$share_dir" ]]; then
    echo "找不到 $share_dir：先构建一次，让 vcpkg 把依赖装好" >&2
    exit 1
fi

rm -rf "$dist_dir"
mkdir -p "$dist_dir"

count=0
for copyright in "$share_dir"/*/copyright; do
    [[ -f "$copyright" ]] || continue
    pkg="$(basename "$(dirname "$copyright")")"
    cp "$copyright" "$dist_dir/$pkg.txt"
    count=$((count + 1))
done

# TagLib 的 MPL 分支是独立文件（版权文件里只有 LGPL-2.1 全文）。
if [[ -f "$share_dir/taglib/COPYING.MPL" ]]; then
    cp "$share_dir/taglib/COPYING.MPL" "$dist_dir/taglib-MPL-1.1.txt"
    count=$((count + 1))
else
    echo "警告：未找到 $share_dir/taglib/COPYING.MPL，taglib-MPL-1.1.txt 将缺失，请核对 TagLib 安装" >&2
fi

# 项目自身许可
repo_root="$(cd "$(dirname "$0")/.." && pwd)"
if [[ -f "$repo_root/LICENSE.txt" ]]; then
    cp "$repo_root/LICENSE.txt" "$dist_dir/music-MIT.txt"
    count=$((count + 1))
fi

manifest="$(dirname "$dist_dir")/LICENSES-MANIFEST.txt"
{
    echo "第三方许可证清单"
    echo "生成时间: $(date '+%Y-%m-%d %H:%M:%S')"
    echo "来源: $share_dir"
    echo "文件数: $count"
    echo
    echo "许可证文件："
    for f in "$dist_dir"/*.txt; do
        printf '  %s\n' "$(basename "$f")"
    done
} > "$manifest"

echo "已收集 $count 个许可证文件到 $dist_dir"
echo "清单：$manifest"
