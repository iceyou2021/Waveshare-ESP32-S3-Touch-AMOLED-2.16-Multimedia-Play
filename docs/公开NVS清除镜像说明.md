# 公开版 16 MB 整片镜像（NVS 已清除）

文件：`../releases/0.9.22/full-flash-16MB-0.9.22-2026-12-12-nvs-erased.bin`  
大小：16,777,216 字节（16 MiB）  
SHA-256：`e525fbaa16ca564d8626726cb82970faf5a0794c0771d0498016ccec2f1f6aba`

该镜像以开发板 2026-12-12 的整片读取结果为基础，将 NVS 分区偏移 `0x9000`、长度 `0x6000` 的内容全部替换为 `0xFF`。NVS 解析校验为零条已保存记录；NVS 以外的其余 16 MB 内容与原镜像逐字节相同。

NVS 原本含有设备的网络和助手凭据，因此本公开镜像会清除这些信息及 NVS 中的其他设置。刷入后需要重新配置 Wi-Fi、MQTT/小智绑定和系统设置。它不是开发板原始备份；原始未清除镜像仅保存在本地，没有上传。

刷写整片镜像会覆盖目标设备的全部 Flash。确认目标为 ESP32-S3、16 MB Flash 后，再在 PowerShell 执行：

```powershell
python -m esptool --chip esp32s3 --port COMx --baud 460800 --before default-reset --after hard-reset write-flash --flash-mode dio --flash-freq 80m --flash-size 16MB 0x0 ../releases/0.9.22/full-flash-16MB-0.9.22-2026-12-12-nvs-erased.bin
```
