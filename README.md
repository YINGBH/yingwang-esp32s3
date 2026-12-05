> **【v3.5.0 最终版 · 2026-12-06】**
> - **两条开发线合并**：夜间两段式显示、性能页、门户 / WiFi 自愈（本机线）与 EVT 事件、
>   状态保持、预渲染补偿（仓库线）全部保留，不再二选一。
> - **夜间两段式**：`22:00–06:00` 关 WiFi 并**强制息屏**（背光全关 + 清屏，按键可临时唤醒 60 秒）；
>   `06:00–08:30` 开 WiFi 做早间认证，屏幕**低亮 10% 只显示 HH:MM**；`08:30` 后恢复正常显示。
> - **新增性能页**：CPU / 内部 RAM / PSRAM / Flash / WiFi 信号一屏只读展示，对应 `/api/perf`。
> - **修复**：DNS 连续失败时不再被「门户可达」刷新看门狗（否则会卡「检测中」一整天）；
>   掉线、退避、非认证时段不再反复弹「检测中」；预渲染被配置改动作废后会自动补画。
> - **事件记录恢复**：在线 / 登录成功失败 / 掉线 / 开网 / 关网，跨重启可查（`EVT`、`EVTCLR`）。
> - **可靠性**：全功能压测 450+ 命令、300 轮状态循环 0 panic；常规使用内存余量 ≥ 50KB。
>   过程与遗留风险见 [docs/可靠性报告.md](docs/可靠性报告.md)。
>
> **升级提示**：应用分区是 **0x20000**，整片镜像是 **0x0**。从 2.27.x 或旧 factory 布局
> （`0x10000`）升级，必须先**整片写一次 `0x0`**，之后才能只更应用。历史版本变更见
> [发布说明.md](发布说明.md)。
# 颖网 · 校园网门户自动认证固件（ESP32-S3）

一块 ESP32-S3 板子替你登录校园网门户：**自己识别验证码、自己提交、掉线自己重登**，
顺带当桌面时钟和三色电子价签的推送网关。整机离线运行，不需要电脑或手机。

![Version](https://img.shields.io/github/v/release/YINGBH/yingwang-esp32s3?label=version&color=blue)
![ESP-IDF](https://img.shields.io/badge/ESP--IDF-5.5.x-blue)
![Platform](https://img.shields.io/badge/platform-ESP32--S3-green)
![License](https://img.shields.io/badge/license-MIT-black)
![Build](https://img.shields.io/badge/build-v5.5.6%20%C2%B7%200%20warnings-success)

[快速开始](#快速开始) · [文档](#文档) · [Star 趋势](#star-趋势) · [支持学校](#支持学校) · [目录](#目录) · [许可](#许可与免责)

![六个界面](docs/screen_preview.png)

> 板子真实截图，2× 放大。状态页和系统页的 WiFi 名 / IP / 账号已打码成占位值。
> 诊断页是板载日志滚动，截图还没导。

## 它做什么

- **自动认证**：开机连上校园 WiFi，被门户劫持就抓参数、取验证码、RSA 加密密码、提交登录；
  掉线按 30s → 30min 退避重试
- **本地验证码**：62×25 的 CNN（19 万参数）跑在片内，不联网也能认；每一位置信度低于 0.90
  就换一张图（取图不消耗登录次数）
- **追踪标签扫描**：被动监听 BLE 广播，按厂商指纹识别苹果/谷歌/三星/Tile/DULT/华为/小米标签，本地屏幕显示统计（带厂商 logo）
- **电子价签**：BLE 直驱 296×128 三色墨水屏，每天推一次日期 / 日历 / 天气，含日出日落
- **网页后台**：USB 连上后浏览器里看屏幕、按键、改配置、拉日志、**上传固件 OTA**（分区表为 `ota_0/ota_1` 双分区，写另一槽，失败还能回滚旧槽）
- **屏幕界面**：**16 屏可翻页** —— 状态 / 信息 / 时钟 / 日历 / 诊断 / 系统 / 价签 / 倒计时 / 秒表 / 作息 / **统计**（每天登录成功失败次数、连续成功天数、称号、全网排名）/ **追踪标签** / **天气**（当前 + 3 天预报、日出日落、空气质量）/ **二维码**（扫码连 WiFi / GitHub 仓库，短按 BOOT 切换）/ **网页**（长按 BOOT 启停）/ **性能**（CPU、内存、PSRAM、Flash、WiFi 信号）；另有 1 屏隐藏的模型信息页（状态页长按 BOOT 进）
- **外观自定义**：11 套配色（含 6 套二次元）+ 自定义背景/强调色，边框 · 角标图标 · 角标文字

## 真机实拍

| 整机（状态页） | 电子价签 + 手持机 |
|---|---|
| ![整机](docs/photos/device-desk.jpg) | ![价签](docs/photos/esl-handheld.jpg) |
| 3D 打印外壳，USB-C 供电兼调试口 | BLE 推完显示「推图完成」，296×128 三色屏 |

| 模型页（板载 CNN） | 价签页（按键说明） |
|---|---|
| ![模型](docs/photos/model-page.jpg) | ![价签页](docs/photos/esl-page.jpg) |
| 187K 参数 / 374KB / 8 个 INT16 张量 | 屏型号、按键说明、手机连接提示 |

更多见 [docs/photos/](docs/photos/)。实拍图已裁掉拍摄水印（原来带有地点和署名），
屏幕上的真实 WiFi 名、内网 IP、城市名做了马赛克。

## 网页后台

USB 连上板子，浏览器打开就是这套界面（不用装驱动、不用 WiFi）：看屏、远程按键、传背景图、
改全部配置、拉板上日志、上传 `.bin` 直接 OTA（写 `ota_0/ota_1` 中空闲的那一槽）。
下面这张是界面本身（值都是占位符）：

![网页后台](docs/web-page.png)

省电那一段有几项容易忽略的开关：**充电时也熄屏**（`charge_off`）、**熄屏亮度 0-100**
（`off_bright`，`0` = 全黑并清屏，`>0` = 低亮度常显）、**夜间只显示时间**（`night_lite`，
默认开启，作为 `06:00–08:30` 早间低亮的开关之一）。

夜间显示从 v3.5 起分两段，不再是一整夜的同一种状态：

| 时段 | WiFi | 屏幕 |
|---|---|---|
| `22:00–06:00` | 关闭 | **强制息屏**：背光 0、清屏；任意键临时唤醒 60 秒 |
| `06:00–08:30` | 打开，做早间认证 | **低亮 10%**，黑底只画 `HH:MM`，分钟级刷新 |
| `08:30` 以后 | 正常 | 恢复正常亮度与完整界面 |

> 版本号只在一处维护：仓库根目录的 **VERSION** 文件（CMakeLists.txt 读它当 PROJECT_VER，
> 打包脚本也从它取）。改版本号只改这一个文件，别在文档里手写版本。

## 快速开始

```bash
# 1. 环境：ESP-IDF v5.5.x（实测 5.5.6）
git clone -b v5.5.6 --recursive https://github.com/espressif/esp-idf.git
cd esp-idf && ./install.sh esp32s3 && . ./export.sh

# 2. 配置：复制模板，填自己的 WiFi 和宽带账号
copy main\app_config.example.h main\app_config.h    # Linux / macOS 用 cp

# 3. 编译烧录（一键脚本会顺带生成字体、烧模型）
一键编译.bat
```

不想装 IDF 的话，双击 `烧录.bat COM5` 也能把现成镜像烧进去。模型单独写 `0xC10000`：

```bash
python -m esptool --chip esp32s3 -p COM5 -b 921600 write_flash 0xC10000 model_q.bin
```

**不想装 IDF**：直接下 Release 里的整片镜像，一步烧完（占位符配置，不含真实账号）：

```bash
python -m esptool --chip esp32s3 -p COM5 -b 921600 write_flash 0x0 yingwang-v3.5.0-full.bin
```

> ⚠️ **只用于全新板子或故意清空配置**。整片镜像的 `0x9000`（NVS 分区）是空白的，
> 写到 `0x0` 会**擦掉已保存的 WiFi 密码、宽带账号、门户地址、主题等全部配置**。
> 已经配好、只是想升级固件的板子请用 `烧录.bat`（`idf.py flash` 只覆盖
> bootloader / 分区表 / app，不碰 NVS），或只写 app：
> `write_flash 0x20000 yingwang-v3.5.0.bin`。
> 烧 full.bin 前务必确认能重新填回密码（密码不进 GET 返回，也没法从板子读回）。

烧完用 USB 网页后台填 WiFi / 宽带账号 / 门户地址即可，不需要联网也能填。
细节见 [docs/固件与烧录.md](docs/固件与烧录.md)。

**网页后台怎么开**：板子联网后，浏览器直接打开 `http://<板子IP>/` 即可配置、抓屏、OTA；
没联网时也可以在「网页」页长按 BOOT 启动（串口 `WEB` 等价）。USB 网页工具与本地 `serve.py`
已移除，不再需要电脑装任何东西。

门户地址、AC IP、校园网 SSID **都可以在网页后台或串口里改**（`SET portal_base=...`），
写进 NVS 掉电不丢，不用重新编译；`app_config.example.h` 里那三项只是出厂默认值。
详细步骤见 [快速上手.md](快速上手.md)。

## 已验证

不是只编译过，真机跑通了完整链路（ESP32-S3 16MB / 8MB PSRAM）。

**v3.5.0（2026-12-06，最终版）**

- 全功能压测：串口 450+ 条命令（16 屏翻页、按键、模型页、价签缓冲、截图、日志、294 条状态循环）通关，
  `panic` / 看门狗 0 次，`abn=0`；
- 网页接口：`/api/state` 10/10、`/api/perf` 5/5、`/api/log` 2/2，单请求 0.75–0.88 s；
- 夜间两段式实测：`uptime 126 s` 进入 `睡眠模式`，日志
  `夜间休眠：息屏（背光全关）` / `22:00~06:00 省电：关闭 WiFi`；
- 认证链路：探测 → 验证码本地识别 → RSA 提交 → 已在线顶号，最终 `state=已认证`、`192.168.3.250`。

**2026-11-14 首次全链路**

- 取验证码 → 本地 CNN 识别 `8570`（置信度 0.98 / 1.00 / 0.99 / 0.98，4.4ms 推理）
- RSA 加密提交 → 门户提示「您当前登录的用户已在线」→ **自动走强制顶号** → 「本机已授权」
- 探测 `generate_204` 返回 204，判定在线，记入当日统计
- 顺便把三色电子价签推了一次：`每日刷屏结果: ESP_OK`

断电重启后从 NVS 读回配置，自动连 WiFi（WPA2，-45 dBm）→ 判定在线，不需要重新登录。
完整数据与遗留风险见 [docs/可靠性报告.md](docs/可靠性报告.md)。

## 硬件

| 项 | 型号 |
|---|---|
| 主控 | ESP32-S3（16MB Flash / 8MB PSRAM） |
| 屏幕 | 1.54 寸 240×240 TFT（ST7789），SPI |
| 电子价签 | 盒马 HINK-E029A14-A1（296×128，黑白红三色，BLE） |
| 麦克风 | PDM 麦克风（可读环境音量；网页上的录音面板已移除，见 `docs/踩坑记录.md`） |

引脚定义在 `components/bsp_nologo/include/board_pins.h`，换板子只用改这个文件。

## 文档

| 文档 | 内容 |
|---|---|
| [快速上手.md](快速上手.md) | 三步跑起来的完整版，含常见报错 |
| [训练指南.md](训练指南.md) | 换一所学校：怎么采集、训练、量化验证码模型 |
| [docs/抓登录.md](docs/抓登录.md) | **电脑端抓登录脚本**：一条命令探出门户地址/AC/SSID，或起代理记录真登录请求（Release 里有免安装 exe） |
| [docs/固件与烧录.md](docs/固件与烧录.md) | 现成镜像 / 自己编译 / 四个分区怎么烧 |
| [docs/每日登录.md](docs/每日登录.md) | **每天几点登录**：06:00 定时、22:00–06:00 关网、失败退避，以及「6 点没登上」怎么查 |
| [docs/串口命令.md](docs/串口命令.md) | 串口 / 网页后台能发哪些命令 |
| （已移除） | USB 串口网页工具已删除，改用板子自带网页 `http://<板子IP>/` |
| [docs/功能巡检.md](docs/功能巡检.md) | 全功能巡检结论（含 WiFi 掉线观察项） |
| [docs/可靠性报告.md](docs/可靠性报告.md) | **v3.5.0 压测与可靠性评估**：通过项、失败项、遗留风险、复现步骤 |
| [docs/代码审查.md](docs/代码审查.md) | 扫描功能的审查结论、已修/未修问题 |
| [docs/追踪标签.md](docs/追踪标签.md) | **扫描页怎么用**，以及怎么加新厂商指纹（含原始载荷分析） |
| [docs/踩坑记录.md](docs/踩坑记录.md) | 调试时踩过的坑和真实原因 |
| [docs/学校名单.md](docs/学校名单.md) | 已验证的学校 / 运营商，以及新增一所学校的步骤 |
| [发布说明.md](发布说明.md) | 这个发布版做过哪些处理和验证 |
| [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) | 第三方组件与字体许可 |

## 目录

```
main/                 主循环、界面渲染
components/
  portal/             门户协议：探测、取码、RSA 登录
  captcha/            验证码模型加载与推理
  esl_ble/            电子价签 BLE 协议与画布
  net_wifi/ net_clock/ calendar/ stats/ qrcodegen/ logring/ usb_console/ ...
tools/                字体生成；captcha_train/ 是验证码采集训练工具
web/                  网页后台（USB 连上后打开）
model_q.bin           验证码模型（烧到 0xC10000）
```

## 支持学校

| 学校 | 运营商 | 状态 |
|---|---|---|
| 太原理工大学 | 中国联通 | ✅ 真机跑通（2026-11） |

完整名单、已验证的门户特征、以及「怎么加一所新学校」见 [docs/学校名单.md](docs/学校名单.md)。

## 换一所学校

第一步不是改代码，是**把门户参数抓下来**。仓库带了一个电脑端脚本，纯标准库、不依赖任何东西：

| 方式 | 怎么用 |
|---|---|
| **免安装 exe**（推荐给没装 Python 的） | 从 [Release](https://github.com/YINGBH/yingwang-esp32s3/releases/latest) 下 `capture-login.exe`，和 `抓登录.cmd` 放同一个目录，双击 `抓登录.cmd` |
| 有 Python | `python tools/capture_login.py probe` |

连上校园网（还没认证）后跑一次，它会直接打印这三行，粘进网页后台或串口就行：

```text
SET portal_base=http://10.0.0.1:8090
SET portal_ac=10.0.0.1
SET portal_ssid=校园网-SSID
```

顺手还会：判断门户是不是 `*.wlan` 那套（决定要不要改 `components/portal/`）、
抓一张验证码存到 `capture/captcha.png`（看形状要不要重训）。
不知道新门户长什么样时，用 `proxy` 模式起个本地代理，把浏览器真登录的请求记下来（密码自动打码）。
细节见 [docs/抓登录.md](docs/抓登录.md)。

参数填完再谈改代码：门户地址、AC IP、校园网 SSID 都能在网页后台改（不用编译），但**接口路径、
表单字段、RSA 公钥、判定关键字**仍按作者学校写死，换学校还得改 `components/portal/`；
验证码基本也要重训，流程见 [训练指南.md](训练指南.md)。
没有验证码的门户直接跳过识别，能省掉最麻烦的一步。

## Star 趋势

![Star History](docs/star-history.svg)

> 这张图由仓库里的 `.github/workflows/star-history.yml` 每天自动更新
> （`tools/star_history.py` 拉 GitHub stargazers 接口画 SVG），不依赖第三方图床。
> 想看可交互版本：[star-history.com](https://star-history.com/#YINGBH/yingwang-esp32s3&Date)

## 许可与免责

MIT，见 [LICENSE](LICENSE)。第三方署名见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)，
点阵字体用思源黑体 + Noto Sans Mono（SIL OFL-1.1）渲染，可随源码分发。

> ⚠️ 仅用于**自己账号**的自动登录。请勿用于绕过他人认证、批量蹭网、代挂账号或商业用途。
> 门户协议随时可能变更，使用风险自负。

本仓库只含板端固件：**不含** PC 端脚本 / 浏览器扩展，也**不含**任何真实账号、密码、SSID、IP、MAC。
