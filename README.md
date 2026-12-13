# ESP-Music 固件

ESP32-S3 音乐终端固件。支持 Navidrome 与 QQ 音乐双音源，并可在三种输出之间切换：

- ESP 本机：ESP 解码，经 I2S 输出到 ES8388
- 服务器 USB DAC：ESP 作为遥控器和显示屏，服务器 mpv 出声
- 蓝牙音箱：服务器 mpv 经 PulseAudio 输出到 A2DP

仓库当前主线分支：`breadboard`。

## 当前功能

- 双音源：Navidrome / QQ 音乐
- 服务器播放状态镜像
- 蓝牙音箱配对与切换
- 蓝牙 QQ 歌曲完整缓存后播放
- 缓存准备时灰色进度条和真实下载百分比
- 本机播放、暂停、拖动、自动下一首
- 屏幕播放页、列表、菜单、搜索和系统信息
- 中文拼音屏幕搜索
- 本地网页控制台和 OTA
- WiFi STA/AP 配网与自动重连
- 收藏、最近播放和封面缓存落盘
- 定时关闭
- QQ 扫码登录状态页

## 硬件

当前分支是面包板变体：

| 部件 | 说明 |
|---|---|
| 主控 | ESP32-S3 N16R8，16MB Flash + 8MB PSRAM |
| Codec | ES8388，I2C 控制 + I2S 音频 |
| 功放 | PAM8406，面包板变体启用 |
| 屏幕 | ST7735 160×128 SPI |
| 按键 | K1–K4 |

引脚：

| 功能 | GPIO |
|---|---|
| I2C | SDA=1, SCL=2 |
| I2S | MCLK=42, BCLK=41, WS=39, DOUT=40, DIN=38 |
| PAM8406 | PA_EN=47 |
| LCD | SCLK=4, MOSI=5, RST=6, DC=7, CS=15, BL=16 |
| 按键 | K1=3, K2=8, K3=18, K4=17 |

面包板变体的 K1 使用 GPIO3。GPIO3 是 strapping 脚，上电时不要按住 K1。

PCB V2 使用 K1=GPIO38，并关闭 PAM8406/I2S DIN。切换板型时使用
`CONFIG_BOARD_VARIANT_BREADBOARD`，不要手改 `sdkconfig.local` 绕过同步脚本。

## 按键

| 页面 | K1 | K2 | K3 | K4 |
|---|---|---|---|---|
| 播放页短按 | 下一首 | 播放/暂停 | 上一首 | 换来源 |
| 播放页长按 | 收藏 | 音量 | 列表 | 菜单 |
| 列表/菜单 | 上/左 | 下/右 | 确认 | 短按返回/长按播放页 |
| 搜索输入 | 右移 | 左移 | 输入/选字 | 返回 |

## 编译

需要 ESP-IDF v5.5.x。

在完整工作区中推荐使用：

```powershell
cd E:\program\esp-music
$env:PROCESSOR_ARCHITECTURE='AMD64'
& "C:\Program Files\Git\bin\bash.exe" /e/program/esp-music/server/_scratch/_build.sh
```

或直接：

```bash
cd firmware
/e/Espressif/idf.sh build
```

OTA：

```powershell
cd server\_scratch
.\venv\Scripts\python.exe .\_ota.py
```

USB 烧录：

```bash
/e/Espressif/idf.sh -p COM4 flash monitor
```

## 配置

敏感配置放 `sdkconfig.local`，该文件被 Git 忽略：

```text
CONFIG_APP_WIFI_SSID="..."
CONFIG_APP_WIFI_PASSWORD="..."
CONFIG_APP_NAV_HOST="http://192.168.0.116:4533"
CONFIG_APP_NAV_USER="..."
CONFIG_APP_NAV_PASS="..."
```

QQ 契约层地址和 Navidrome 配置也可以运行后通过网页控制台或屏幕设置写入 NVS。

`CMakeLists.txt` 会在 configure 前运行 `tools/sync_sdkconfig.py`，强制把
`sdkconfig.local` 和 `sdkconfig.forced` 同步到生成的 `sdkconfig`。

## 资源生成

网页、图片、字库、拼音表打包到 `assets.bin`：

```bash
python tools/gen_ui_png.py
python tools/gen_pinyin.py
python tools/gen_ui_text.py
python tools/gen_assets.py
```

修改 `assets_src/web/index.html` 后必须重新运行 `tools/gen_assets.py`，再构建固件。

## 组件

| 组件 | 作用 |
|---|---|
| `app_core` | 播放状态快照 |
| `board` | GPIO、I2C、I2S、LCD、ES8388、按键 |
| `audio_engine` | HTTP 音频源、解码、环形缓冲、I2S、24bit |
| `subsonic` | Navidrome/Subsonic 协议、封面、歌词 |
| `qqmusic` | QQ 契约层客户端、扫码登录 |
| `player` | 队列、模式、本机/远程播放、蓝牙音箱、定时关闭 |
| `ui` | LVGL 页面、封面任务、按键分发 |
| `web_console` | 本地网页控制台和 OTA |
| `net_mgr` | WiFi STA/AP 和配网 |
| `settings` | NVS 设置 |
| `store` | cache 分区、最近播放、收藏、封面缓存 |

## 关键约束

- 内部 SRAM 常态非常紧张；新任务和新页面必须按需创建或使用 PSRAM。
- `httpd` 需要约 8KB 栈，不能在它之前抢占内部 SRAM。
- UI、网页和按键只通过 `player` 命令队列控制播放。
- UI/网页读取 `app_core` 快照，不直接操作音频引擎。
- 蓝牙模式不预取下一首。
- 封面和音频缓冲优先 PSRAM。
- 不在仓库中保存 WiFi、Navidrome、QQ 或 OTA 凭据。

## 文档

当前完整文档在硬件/项目仓库：

- [系统架构](https://github.com/spring-soft/lychee-music-hardware/blob/main/docs/architecture.md)
- [开发与部署](https://github.com/spring-soft/lychee-music-hardware/blob/main/docs/development.md)
- [运行与运维](https://github.com/spring-soft/lychee-music-hardware/blob/main/docs/operations.md)
- [接口](https://github.com/spring-soft/lychee-music-hardware/blob/main/docs/api.md)
