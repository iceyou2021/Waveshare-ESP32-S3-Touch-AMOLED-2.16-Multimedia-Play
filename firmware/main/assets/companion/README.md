# 小智人物与房间素材

来源：[SmartArduino/pxa-apps 的 xiaozhi 应用](https://github.com/SmartArduino/pxa-apps/tree/main/xiaozhi)。导入日期：2026-11-07。

人物八张 PNG 和房间四张 PNG 均为上游原文件，保留原始像素、透明度、尺寸和姿态。本项目只在运行时缩放显示，没有重新生成或修改人物图像。各文件来源 URL、大小与 SHA-256 记录在 `sources.json`。

上游应用使用 Apache License 2.0，原许可保留为本目录 `LICENSE`。上游说明这些人物及房间来自其生成图集；原图集、生成提示词和处理脚本可在上游 `art/` 和 `tools/prepare_art.py` 查看。

固件内嵌压缩 PNG，不依赖存储卡。运行时只保留一个房间及最多两个已解码人物姿态，退出小智页面时释放。
