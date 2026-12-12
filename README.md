> **使用声明（摘要）**
> **本项目仅供学习与个人研究使用；请勿用于未授权网络，或规避他人/组织的网络管理与计费规则。**
> 本项目是个人自用的校园网 / 宽带自动认证客户端，与任何学校、运营商或设备厂商无隶属或背书关系。
> 请只填入**你自己的账号**，并遵守所在学校与运营商的使用条款；软件按 MIT 「原样」提供，不提供任何担保。
> 第三方署名、字体与字表许可、验证码训练数据说明，见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。
> **当前版本：3.6.3**（唯一准绳是根目录 `VERSION`；下方更新日志为历史归档，不再逐条同步到最新）。

---

> **【v3.0.5 2026-12-02】**
> - 新增串口 `WEB` 命令：启停板载网页，等价长按 BOOT（顺带修好"启动网页后没切到网页页、
>   170ms 就被自动关掉"的问题）。无头环境终于能测 HTTP 接口了。
> - 网页 OTA 增加镜像头校验：原来传错文件会先擦 6MB、写完才报 invalid magic，
>   且那时连接已被掐断，客户端只看到"连接被重置"。现在先收第一块验 `0xE9`，
>   不对直接回一句「不是固件镜像」，不擦不写。
> - 实测三条接口：`/api/set`（1.5K/2.9K 正常、4K 回 413 且不落配置）、
>   `/api/log`（3.6KB）、`/api/ota`（2.1MB 真机升级 → 写 ota_1 → 重启运行 3.0.5）。
>
> **【v3.0.4 2026-12-02 内存】**
> - webui 的三个请求缓冲（body/lbuf/buf，共 11K）与 OTA 分块接收缓冲（4K）搬到 PSRAM：
>   这些只在 httpd 任务里读写、不涉及 DMA，留在内部 RAM 只是白占。
> - WiFi 动态 RX 缓冲上限 24 → 16（按需申请的内存池，峰值最多省约 13K）。
> - **这次没有动任何任务栈**（3.0.3 的教训：栈只加不减）。
>
> **【v3.0.3 2026-12-02 紧急】**
> - **eslpre 任务栈 3072 → 5120**：2.27.27 那次"内存优化"把它从 4096 压到 3072，
>   实测高水位只剩 **16 字节**，再深一层就溢出。它跑的是 BLE 起栈 + 整屏预渲染，
>   溢出会踩坏相邻堆块 —— 和 11:2x 那次 `netif_send_garp` 拿到垃圾指针的现象对得上，
>   是目前最可疑的根因。
> - 其余任务栈实测余量充足（cal 3.2K / flog 2.3K / nightwifi 2.0K / ui 1.8K）。
>
> **【v3.0.2 2026-12-02】**
> - 新增**启动统计**：跨重启累计「第几次启动 / 异常重启次数 / 上次异常原因」。
>   只统计 panic、看门狗、掉电、CPU 锁死；USB 复位/软复位/上电不算，插拔数据线不会污染数据。
>   串口 `BOOTLOG` 查看、`BOOTCLR` 清零；`GET` 与网页 `/api/state` 里多了 `boots`/`abn`/`abn_reason`；
>   系统页右下角在出现过异常后显示「重启N 崩M」。
> - 复位原因的中文表原来在 main.c 和 usb_console 各写一份，合并为 `app_reset_text()` 一份。
>
> **【v3.0.1 稳定版 2026-12-02】**
> - **验证码 100% 认错的真凶**：模型权重加载错位 4 字节（PSRAM 只给 4 字节对齐，代码又"向上取整到 8"），
>   8 个张量整体平移，模型照样输出置信度 1.00 但结果是垃圾。改用 `heap_caps_aligned_alloc(8, ...)` 并对齐断言。
> - **被内存门槛误杀的三项**：天气/空气质量是明文 http 却按 TLS 35K 判断；在线日历的 TLS 缓冲其实在 PSRAM 却查内部 RAM。
>   价签自动推送门槛 60K→24K（原来长期达不到，自动推送几乎永远被跳过）。
> - **内存优化**：内部空闲 69K→86K、最大连续块 26K→44K（WiFi 静态 TX 缓冲 16→8、TCP 窗口 32K→16K、任务栈按实测收紧）。
> - **体验**：手动刷天气改任务通知唤醒（省 0~1 秒），瞬时碎片自动重试；修 web 表单被截断、按字节截断汉字读越界。
> - **统一分区表为 OTA 双分区**：应用写 **0x20000**，整片镜像写 **0x0**。
>   ⚠️ 从旧布局（factory@0x10000）升级，必须**整片写 0x0 一次**，之后才能按 0x20000 只更应用。
> 以下旧内容若提到 USB 网页工具、0x10000、无 OTA、强制 HT20 等，均已过时，以本段为准。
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
- **网页后台**：USB 连上后浏览器里看屏幕、按键、改配置、拉日志、**上传固件 OTA**（分区表为 `ota_0/ota_1` 双分区，写另一槽）。**回滚说明**：当前固件在 `app_main()` 一开始就调用 `esp_ota_mark_app_valid_cancel_rollback()`，所以实际行为是“新镜像刷入后直接生效”，**不做自动回滚**；若需要“新镜像启动异常自动退回旧槽”，必须把该调用延后到开机自检通过之后（需改代码并真机验证）。
- **屏幕界面**：14 屏可翻页 —— 状态 / 信息 / 时钟 / 日历 / 诊断 / 系统 / 价签 / 倒计时 / 秒表 / 作息 / **统计**（每天登录成功失败次数、连续成功天数、称号、全网排名）/ **追踪标签** / **天气**（当前 + 3 天预报、日出日落、空气质量）/ **二维码**（扫码连 WiFi / GitHub 仓库，短按 BOOT 切换）；另有 1 屏隐藏的模型信息页（状态页长按 BOOT 进）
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
默认开启）。最后一项和 22:00–06:00 关 WiFi 同时生效：背光压到 10、黑底只画 HH:MM，
分钟级刷新，不画天气/日期/状态栏/装饰；按键临时唤醒 60 秒后可正常翻页，到点自动回去。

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
python -m esptool --chip esp32s3 -p COM5 -b 921600 write_flash 0x0 yingwang-v2.27.14-full.bin
```

> ⚠️ **只用于全新板子或故意清空配置**。整片镜像的 `0x9000`（NVS 分区）是空白的，
> 写到 `0x0` 会**擦掉已保存的 WiFi 密码、宽带账号、门户地址、主题等全部配置**。
> 已经配好、只是想升级固件的板子请用 `烧录.bat`（`idf.py flash` 只覆盖
> bootloader / 分区表 / app，不碰 NVS），或只写 app：
> `write_flash 0x10000 yingwang-v2.27.14.bin`。
> 烧 full.bin 前务必确认能重新填回密码（密码不进 GET 返回，也没法从板子读回）。

烧完用 USB 网页后台填 WiFi / 宽带账号 / 门户地址即可，不需要联网也能填。
细节见 [docs/固件与烧录.md](docs/固件与烧录.md)。

**网页后台怎么开**：Windows 双击 `web\启动网页.cmd`（免安装），其他系统
板子自带网页服务：板子联网后，浏览器直接打开 `http://<板子IP>/` 即可配置、抓屏、OTA（不需要 USB 线，也不再需要本地 serve.py）。

> 不想 clone 整个仓库：Release 里有单独的 **`yingwang-web-tool-v2.27.13.zip`**，
> 解压后双击 `启动网页.cmd` 就能用。

门户地址、AC IP、校园网 SSID **都可以在网页后台或串口里改**（`SET portal_base=...`），
写进 NVS 掉电不丢，不用重新编译；`app_config.example.h` 里那三项只是出厂默认值。
详细步骤见 [快速上手.md](快速上手.md)。

## 已验证

不是只编译过，真机跑通了完整链路（2026-11-14，ESP32-S3 16MB/8MB PSRAM）：

- 取验证码 → 本地 CNN 识别 `8570`（置信度 0.98 / 1.00 / 0.99 / 0.98，4.4ms 推理）
- RSA 加密提交 → 门户提示「您当前登录的用户已在线」→ **自动走强制顶号** → 「本机已授权」
- 探测 `generate_204` 返回 204，判定在线，记入当日统计
- 顺便把三色电子价签推了一次：`每日刷屏结果: ESP_OK`

断电重启后从 NVS 读回配置，自动连 WiFi（WPA2，-45 dBm）→ 判定在线，不需要重新登录。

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

本仓库含板端固件，以及 `tools/` 下的电脑端辅助脚本（`capture_login.py` 抓登录、`captcha_master` 验证码母程序、`captcha_train` 训练/生成数据）；**不含**浏览器扩展，也**不含**任何真实账号、密码、SSID、IP、MAC。
