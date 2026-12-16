# AMOLED Media

一个运行在 **微雪 ESP32-S3-Touch-AMOLED-2.16**（480×480 AMOLED，16 MB Flash / 8 MB PSRAM）上的中文多媒体固件，并集成原生「小智 AI」语音助手。全部界面基于 LVGL 9.3，使用 ESP-IDF 6.0.2 构建。

当前版本：**0.9.22**（当前固件见 `releases/0.9.22/`）。

---

## 功能一览

- **相册**：全屏 JPG / PNG，双击 1×/2×/3× 放大、单指平移、EXIF 方向识别、最大 6400 万像素、后台预取下一张、自动轮播。长按可设为壁纸 / 开机动画 / 关机动画。
- **视频**：AVI（MJPEG + PCM 音轨），左右滑动切换、上下滑动调亮度音量、轻点呼出进度条与倍速（0.5×/1×/1.5×/2×）、暂停后滑动单帧步进。
- **音乐**：MP3 / WAV，封面（ID3 APIC 与同名 sidecar）、歌词（LRC）、进度拖动、随机 / 列表循环 / 单曲循环。
- **小智 AI**：配网、设备绑定、连续多轮语音对话、滚动聊天气泡、带透明背景的像素人物与房间场景、手机配网与设备控制。
- **工具 / 娱乐**：天气（五天预报、省市区县选择、拼音首字母搜索及经纬度定位）、分贝仪、阅读器、2048、文件管理、录音备忘、粒子引力、刮刮乐、电量续航、无线传文件。
- **系统设置**：屏幕亮度、系统音量、视频切换顺序、自动熄屏时间、天气城市、相册轮播间隔、开机/关机动画、缩略图生成与 USB 读卡器等。
- **无线传文件**：设备自建热点，手机浏览器即可浏览 / 上传 / 下载 / 改名 / 删除 TF 卡文件，无需 App 与路由器。
- **自定义壁纸**：相册长按设为壁纸，首页、工具页、设置页均可透出，带 44% 黑纱保证文字可读。
- **自动校时**：连接已保存的 Wi-Fi 后联网校时，每 6 小时重新校准并更新 RTC。
- **电源管理**：AXP2101 电压与电量显示、趋势续航估算、低电量保护、睡眠定时、闲置自动关机；当前硬件驱动不提供真实电流测量，因此电流/功率显示不可用。

> 历史版本改动与完整的实现细节见 [docs/CHANGELOG.md](docs/CHANGELOG.md)。

---

## 界面截图

图片播放的读取失败会显示文件名并自动跳过。以下截图均由真机通过 USB `h` 快照命令采集，为设备实际显示内容（480×480），包含图片播放页与视频播放页。

| | | |
| :---: | :---: | :---: |
| <img src="docs/release_screenshots/01-home.png" width="160"/><br/>首页 | <img src="docs/release_screenshots/02-assistant.png" width="160"/><br/>小智助手 | <img src="docs/release_screenshots/00-clock-standby.png" width="160"/><br/>时钟待机 |
| <img src="docs/release_screenshots/03-tools-page1.png" width="160"/><br/>工具页 1/2 | <img src="docs/release_screenshots/04-tools-page2.png" width="160"/><br/>工具页 2/2 | <img src="docs/release_screenshots/05-settings.png" width="160"/><br/>系统设置 |
| <img src="docs/release_screenshots/06-weather.png" width="160"/><br/>天气 | <img src="docs/release_screenshots/07-decibel.png" width="160"/><br/>分贝仪 | <img src="docs/release_screenshots/08-reader.png" width="160"/><br/>阅读器 |
| <img src="docs/release_screenshots/09-game2048.png" width="160"/><br/>2048 | <img src="docs/release_screenshots/10-files.png" width="160"/><br/>文件管理 | <img src="docs/release_screenshots/11-recorder.png" width="160"/><br/>录音备忘 |
| <img src="docs/release_screenshots/12-battery.png" width="160"/><br/>电量续航 | <img src="docs/release_screenshots/13-transfer.png" width="160"/><br/>无线传文件 | <img src="docs/release_screenshots/14-particles.png" width="160"/><br/>粒子引力 |
| <img src="docs/release_screenshots/15-scratch.png" width="160"/><br/>刮刮乐 | <img src="docs/release_screenshots/16-music.png" width="160"/><br/>音乐播放 | <img src="docs/release_screenshots/17-charge.png" width="160"/><br/>充电页 |
| <img src="docs/release_screenshots/18-photo-playback.png" width="160"/><br/>图片播放 | <img src="docs/release_screenshots/19-video-playback.png" width="160"/><br/>视频播放 | |

---

## 硬件要求

| 项目 | 要求 |
| --- | --- |
| 开发板 | 微雪 ESP32-S3-Touch-AMOLED-2.16（或同引脚兼容板） |
| 主控 | ESP32-S3，16 MB Flash，8 MB OPI PSRAM |
| 屏幕 | 480×480 AMOLED（SPI） |
| 存储 | TF 卡（存放图片 / 视频 / 音乐 / 歌词） |
| 音频 | 板载 codec、麦克风、扬声器 |
| 按键 | GPIO18（KEY3）短按熄屏 / 亮屏 |

---

## 编译与烧录

### 环境

- ESP-IDF **v6.0.2**（官方完整发布包）
- BSP：`waveshare/esp32_s3_touch_amoled_2_16` 2.0.1
- LVGL 9.3.0（由 `managed_components` 管理）
- Python 3.12 + esptool 5.6.0

### 步骤（Windows / PowerShell）

```powershell
# 1. 把 ESP-IDF 6.0.2 解压到 external/idf/esp-idf-v6.0.2 并执行其 install.ps1 esp32s3
# 2. 编译
.\tools\idf.ps1 build

# 3. 烧录（应用分区，最常用）
python -m esptool --chip esp32s3 -b 460800 --before default-reset --after hard-reset `
  --port COM9 write-flash --flash-mode dio --flash-size 16MB --flash-freq 80m `
  0x20000 build\amoled_media.bin

# 4. 查看串口输出
python .\tools\serial_capture.py --port COM9 --seconds 20
```

> 串口命令表（含所有单字符命令与坐标注入说明）见 [docs/CHANGELOG.md](docs/CHANGELOG.md) 的「串口调试命令」一节。

---

## 目录结构

```
AMOLED-Media-0.9.22-发布包/
├── firmware/main/        # 应用源码（UI、播放器、小智、传文件、电源等）
├── firmware/main/fonts/  # UI 子集字体（含 OFL.txt）
├── managed_components/   # LVGL 等托管依赖（完整保留，可离线重编译）
├── external/             # 字体源与 FFmpeg 9.0.2（转换器源码重建用）
├── config/               # 配置素材
├── tools/                # 编译 / 烧录 / 抓图 / 打包 / 测试脚本
├── docs/
│   ├── CHANGELOG.md      # 完整开发日志与串口命令表
│   └── release_screenshots/  # 本次发布用真机截图（20 张 + 总览）
├── releases/0.9.22/      # 固件发布包（二进制 + 清单 + 烧录脚本）
├── 视频转换器/           # 视频转换器 EXE + 源码 + 许可证 + 说明
├── 完整16MB闪存备份/     # 真机整片 Flash 镜像 + 恢复脚本 + 说明
├── 00-先看我-发布包说明.md
├── CMakeLists.txt        # 工程版本（当前 0.9.22）
├── partitions.csv
├── sdkconfig.defaults
└── dependencies.lock

未打包：build/ 编译中间产物、logs/、历史验证截图、旧版本交付包。
```

---

## 固件发布包

`releases/0.9.22/` 目录包含可直接烧录的四个镜像、`manifest.json`（含 SHA-256）、`flash.ps1` 与 `说明.txt`。仅更新应用时执行 `.\flash.ps1 -Port COM9`；首次烧录或换板执行 `.\flash.ps1 -Port COM9 -Full`。

应用固件 SHA-256：

```
184ca90d45d51b25321687d7ce0520424418b717c595168e3a0183d4ed54528f
```

---

## 视频转换器

`视频转换器/` 内含免安装的 `AMOLED-Media-Converter.exe`（Windows 双击即用）以及完整源码（`video_conversion.py`、`video_converter_gui.py`、`build_video_converter.ps1`）。它把视频 / 图片批量转换成设备可播的 AVI（MJPEG + 16 kHz 单声道 PCM），默认 480×480 / 24 fps，支持文件与文件夹拖拽。用法与重建步骤见 [转换器说明](视频转换器/转换器说明.md)。

## 公开版 16 MB 整片镜像（NVS 已清除）

- [下载 16 MB 镜像](releases/0.9.22/full-flash-16MB-0.9.22-2026-12-16-nvs-erased.bin)（SHA-256：`9339a901a69c62088f80356d43172c298493b4d9efceafaec0740e863db796fa`）。
- NVS 分区 `0x9000–0xEFFF` 已清除；刷入后需重新配置 Wi-Fi、小智绑定和系统设置。
- 应用分区已更新为当前固件。原始整片备份含设备凭据，仅保存在本地；刷写会覆盖目标设备全部 Flash。详情见 [镜像说明](docs/公开NVS清除镜像说明.md)。

## 注意事项

- 小智语音服务由用户自行在 [小智控制台](https://xiaozhi.me/console) 绑定设备；配网使用 2.4 GHz Wi-Fi。
- 截图目录共 20 张（含图片播放、视频播放页），另有 `_overview.png` 总览拼图。
- 仓库包含固件源码和生成后的字库。使用 ESP-IDF 6.0.2 构建。天气地点说明见 [天气地点说明](docs/天气地点说明.md)。
- `sdkconfig` 为本地生成文件，未纳入发布包；按 `sdkconfig.defaults` 生成即可。

---

## 许可证与致谢

- UI 子集字体遵循 SIL Open Font License，见 `firmware/main/fonts/OFL.txt`。
- LVGL、ESP-IDF、espressif BSP 等依赖遵循各自许可证。
- 小智语音协议参考 [xiaozhi-esp32](https://github.com/78/xiaozhi-esp32)。
