# NVS 清除版整片镜像

文件为 `releases/0.9.22/full-flash-16MB-0.9.22-2026-12-16-nvs-erased.bin`。

- 大小：16,777,216 字节
- SHA-256：`9339a901a69c62088f80356d43172c298493b4d9efceafaec0740e863db796fa`
- NVS：`0x9000` 起，长度 `0x6000`，全部为 `0xFF`
- 应用：`0x20000`，SHA-256 `184ca90d45d51b25321687d7ce0520424418b717c595168e3a0183d4ed54528f`

镜像由编译产物和空白 Flash 构建，未使用设备原始备份。刷入后需重新配置 Wi-Fi、小智绑定和系统设置。整片刷写会覆盖目标设备全部 Flash。

在 ESP32-S3、16 MB Flash 设备上执行

```powershell
python -m esptool --chip esp32s3 --port COMx --baud 460800 --before default-reset --after hard-reset write-flash --flash-mode dio --flash-size 16MB --flash-freq 80m 0x0 releases/0.9.22/full-flash-16MB-0.9.22-2026-12-16-nvs-erased.bin
```
