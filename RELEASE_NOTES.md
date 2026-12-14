# AMOLED Media 0.9.22

微雪 ESP32-S3-Touch-AMOLED-2.16 中文多媒体固件 + 原生小智 AI 语音助手。

## 本次改动

- **移除工具页「大肥鱼」**：卡片、`pet_ui.c/.h`、侧键与串口里的宠物入口全部删除，工具页重新按每页 6 张分页。
- **修复小智人物黑色背景方框**：人物表情改用保留 alpha 的 ARGB8888 解码路径，直接把人物合成到房间背景上，黑框消失；普通照片仍走原来的 RGB565 路径。
- 继承 0.9.21：时钟待机页只能用侧键唤醒。
- 继承 0.9.20：修复连续切换视频偶发卡死。

## 功能

相册（双击放大 / 预取 / EXIF）、视频（AVI MJPEG + PCM、滑动切换、倍速、进度、单帧步进）、音乐（MP3/WAV、封面、LRC 歌词）、小智 AI（配网、绑定、连续对话、像素人物）、工具（天气、分贝仪、阅读、2048、文件管理、录音、粒子、刮刮乐、电量、无线传文件）、自定义壁纸与开机/关机动画。

## 固件

| 文件 | 地址 | SHA-256 |
| --- | --- | --- |
| `amoled_media.bin` | 0x20000 | `a595e8a1c14219daa1892d0fb153aaf3bc96c396609cb3eeecbf3b895c056d3e` |

烧录（仅应用）：

```powershell
.\flash.ps1 -Port COM9
```

完整镜像与清单见仓库 `releases/0.9.22/`。

## 截图

![页面总览](docs/release_screenshots/_overview.png)

真机逐页截图见 `docs/release_screenshots/`，共 20 张，含图片播放页（`18-photo-playback.png`）与视频播放页（`19-video-playback.png`）。

## 随包附带

- 视频转换器：`视频转换器/AMOLED-Media-Converter.exe`（免安装）及完整源码，可把视频 / 图片批量转成设备可播的 AVI。
- 完整 16 MB 闪存备份：`完整16MB闪存备份/`，含真机读出镜像与一键恢复脚本（注意其中可能含样机 NVS 数据）。
- 完整工程源码：含 `managed_components/` 与 `external/` 依赖，配合 ESP-IDF 6.0.2 可离线重编译。

## 文档

- 项目说明与截图：[README.md](README.md)
- 发布包导览：[00-先看我-发布包说明.md](00-先看我-发布包说明.md)
- 完整开发日志与串口命令表：[docs/CHANGELOG.md](docs/CHANGELOG.md)
