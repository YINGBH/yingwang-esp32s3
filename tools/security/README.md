# 历史脱敏（方案 A：git-filter-repo 重写历史）

## 为什么需要

`ee34458` 只修了**当前文件**，但真实门户/AC/分配 IP 仍留在旧 commit 里。
任何人 `git log -p` 或翻旧版本仍能看到，fork 也会继承。

> 当前开发机 `github.com:443` 不通（git 传输不可用），REST API 又不能改写历史，
> 所以本目录提供的是**可直接在你联网机器上执行的脚本**，无法代执行 `git push --force`。

## 前置

```bash
pip install git-filter-repo        # 或 apt install git-filter-repo
```

## 步骤（务必在全新 clone 里做）

```bash
# 0. 备份（万一要回退）
git clone https://github.com/YINGBH/yingwang-esp32s3.git yingwang-scrub
cp -r yingwang-scrub yingwang-scrub.bak

# 1. 执行（脚本内含审计 → 确认 → 重写 → 验证 → 强推）
bash tools/security/scrub_history.sh ./yingwang-scrub

# Windows：用 Git Bash / WSL 执行上面这条；PowerShell 直接跑 .sh 不行
```

脚本会：

1. 打印 4 个真实值在历史里的命中数；
2. 检查历史上是否曾提交过 `main/app_config.h`（若曾提交，必须把其中的真实账号/密码/SSID 补进 `replacements.txt`）；
3. 要求输入 `YES`；
4. `git filter-repo --replace-text replacements.txt --force`；
5. 重新扫描所有历史，**任何残留都会中止且不推送**；
6. `git push --force --all` + `--tags`。

## 审计命令（重写前建议自己再跑一遍）

```bash
# 历史里搜具体值
git log -p --all -S'218.26.145.168' --oneline
git log -p --all -S'60.223.0.221'    --oneline

# 历史里是否出现过凭据文件
git log --all --oneline -- main/app_config.h

# 历史里搜索敏感字段
git log -p --all -S'APP_WIFI_PASS' --oneline
```

## 重写后必须做

1. **通知协作者重新 clone**：所有 commit SHA 已变，旧 clone 无法正常 push。
2. **处理 fork**：GitHub fork 网络仍保存旧历史；要求 fork 所有者重新 fork，或删除后重 fork。
3. **彻底清理**：若要求历史中完全不可达，可联系 GitHub Support 清理旧 commit 缓存，
   或直接删库重建（会丢 star/issue）。

## 风险与边界

- 重写不可逆（保留 `.bak` 才能回退）。
- `filter-repo` 默认会移除 `origin`，脚本已重新添加。
- 若历史里含有**真实账号/密码**（早期 `app_config.h` 曾被提交），仅替换 IP 不够，
  必须把那些字符串也加进 `replacements.txt`——脚本第 2 步会提示你。
- 本脚本只做**字面替换**，不做语义判断；替换后请抽查关键 commit 的 diff。