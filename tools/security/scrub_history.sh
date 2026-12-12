#!/usr/bin/env bash
# scrub_history.sh —— 重写 git 历史，抹掉已脱敏文件在旧 commit 中残留的真实值
#
# 必须在「能访问 github.com 的机器」上运行（当前开发机 443 不通，无法代执行）。
# 强烈建议在一份**全新的 clone** 里跑，不要在只此一份的工作目录里跑。
#
# 用法：
#   sudo apt install git-filter-repo    # 或 pip install git-filter-repo
#   ./scrub_history.sh <path-to-fresh-clone> [remote-url]
#
set -euo pipefail

REPO="${1:-.}"
REMOTE="${2:-https://github.com/YINGBH/yingwang-esp32s3.git}"
HERE="$(cd "$(dirname "$0")" && pwd)"
RULES="$HERE/replacements.txt"

cd "$REPO"

command -v git >/dev/null || { echo "缺少 git"; exit 1; }
git filter-repo --version >/dev/null 2>&1 || {
  echo "缺少 git-filter-repo：pip install git-filter-repo（或 apt install git-filter-repo）"; exit 1; }
[ -f "$RULES" ] || { echo "缺少替换规则 $RULES"; exit 1; }

echo "== 1/5 审计：历史里是否还有这些串（应能看到命中） =="
for s in 218.26.145.168 60.223.0.221 60.223.30.135 60.223.81.136; do
  n=$(git log -p --all -S"$s" --oneline | wc -l || true)
  echo "  $s  -> $n 处历史命中"
done

echo
echo "== 2/5 审计：历史上是否曾提交过凭据文件（若命中，必须补进 replacements.txt） =="
git log --all --oneline -- main/app_config.h 2>/dev/null | head -5 || true
git log -p --all -S'APP_WIFI_PASS' --oneline 2>/dev/null | head -5 || true

echo
read -r -p "确认改写历史并强制推送？输入 YES 继续：" ok
[ "$ok" = "YES" ] || { echo "已取消"; exit 1; }

echo "== 3/5 重写历史 =="
git filter-repo --replace-text "$RULES" --force

echo "== 4/5 验证：当前所有历史里是否还残留 =="
bad=0
for s in 218.26.145.168 60.223.0.221 60.223.30.135 60.223.81.136; do
  if git log -p --all -S"$s" --oneline | grep -q .; then
    echo "  ✗ 仍有残留: $s"; bad=1
  else
    echo "  ✓ 已清除: $s"
  fi
done
[ "$bad" -eq 0 ] || { echo "验证未通过，不要推送"; exit 1; }

echo "== 5/5 强制推送 =="
git remote remove origin 2>/dev/null || true
git remote add origin "$REMOTE"
git push --force --all origin
git push --force --tags origin

echo
echo "完成。后续必须做："
echo "  1. 通知所有协作者重新 clone（旧 clone 的历史已失效）"
echo "  2. GitHub 上的 fork 仍保存旧历史，需联系 fork 所有者同步或删除后重 fork"
echo "  3. 若要求彻底，可联系 GitHub Support 清理旧 commit 缓存，或删库重建"