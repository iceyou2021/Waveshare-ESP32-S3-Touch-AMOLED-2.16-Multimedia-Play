# 图片播放失败处理与 NVS 清除版整片镜像

## 图片播放修改（2026-12-15）

- 移除图片打开时的“正在加载图片”提示。
- 图片仍在后台解码；等待期间保留滑动切换和返回操作。
- 解码失败时显示失败文件名，短暂停留后自动尝试下一张；当前范围内图片均失败时自动返回相册列表，避免页面卡死。
- 使用 ESP-IDF 6.0.2 编译通过；新版应用已写入 COM6，esptool 哈希校验通过。没有播放声音或调整音量。

## 公开版整片镜像

文件：`../releases/0.9.22/full-flash-16MB-0.9.22-2026-12-12-nvs-erased.bin`  
大小：16,777,216 字节（16 MiB）  
SHA-256：`5b162a46091f4f415cc636a320086a48cebc94cf27f441a7220b90c4595b939d`

该镜像基于 2026-12-12 的 16 MB 整片读取结果生成：NVS 分区 `0x9000`、长度 `0x6000` 全部清为 `0xFF`；应用分区 `0x20000` 更新为当前 13,054,224 字节固件，SHA-256 为 `08075782bf109fab2028dc1ded72449d2d56beffd399f5148fbdc08b25bc3401`。NVS 解析结果为零条记录。除 NVS 和当前应用数据外，其余字节与原始整片镜像一致。

NVS 原本包含设备网络和助手凭据，因此此公开镜像会清除这些凭据及其他 NVS 设置。刷入后需重新配置 Wi-Fi、小智/MQTT 绑定与系统选项。它不是设备原始备份；原始未清除镜像只保存在本地。

刷写会覆盖目标设备全部 Flash。确认目标是 ESP32-S3、16 MB Flash 后执行：

```powershell
python -m esptool --chip esp32s3 --port COMx --baud 460800 --before default-reset --after hard-reset write-flash --flash-mode dio --flash-freq 80m --flash-size 16MB 0x0 ../releases/0.9.22/full-flash-16MB-0.9.22-2026-12-12-nvs-erased.bin
```
