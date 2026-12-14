"""Package the tested binaries without including the original device backup."""
import hashlib
import json
import shutil
import struct
import zipfile
import argparse
from pathlib import Path

root = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser()
parser.add_argument('--build-dir', default='build')
parser.add_argument('--quiet', action='store_true', help='Label the silent hardware-test variant')
args = parser.parse_args()
build = root / args.build_dir
app = (build / 'amoled_media.bin').read_bytes()
# The ESP application descriptor starts after the image and first segment headers.
if len(app) < 80 or struct.unpack_from('<I', app, 32)[0] != 0xABCD5432:
    raise SystemExit('Invalid ESP application descriptor')
version = app[48:80].split(b'\0', 1)[0].decode('ascii')
if version not in {'0.2.0', '0.3.0', '0.4.0', '0.5.0', '0.6.0', '0.6.1', '0.7.0', '0.7.1', '0.7.2', '0.7.3', '0.8.0', '0.8.1', '0.8.2', '0.8.3', '0.8.4', '0.8.5', '0.9.0', '0.9.1', '0.9.2', '0.9.3', '0.9.9', '0.9.10', '0.9.11', '0.9.12'}:
    raise SystemExit(f'Add release notes before packaging {version}')
release = root / 'releases' / version
if args.quiet:
    release = release / 'quiet'
release.mkdir(parents=True, exist_ok=True)
sources = {
    'bootloader.bin': ('bootloader/bootloader.bin', '0x0'),
    'partition-table.bin': ('partition_table/partition-table.bin', '0x8000'),
    'ota_data_initial.bin': ('ota_data_initial.bin', '0xf000'),
    'amoled_media.bin': ('amoled_media.bin', '0x20000'),
}
manifest = {'board': 'ESP32-S3-Touch-AMOLED-2.16', 'version': version,
            'variant': 'silent-test' if args.quiet else 'normal-audio',
            'flash_size': '16MB', 'idf': '6.0.2', 'files': {}}
for name, (source, offset) in sources.items():
    target = release / name
    shutil.copy2(build / source, target)
    manifest['files'][name] = {'offset': offset, 'size': target.stat().st_size,
        'sha256': hashlib.sha256(target.read_bytes()).hexdigest()}
(release / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n', encoding='utf-8')
(release / 'flash.ps1').write_text('''param([string] $Port = 'COM6', [switch] $Full)
$ErrorActionPreference = 'Stop'
Push-Location $PSScriptRoot
try {
    if ($Full) {
        python -m esptool --chip esp32s3 --port $Port --baud 460800 --after watchdog-reset write-flash --flash-mode dio --flash-freq 80m --flash-size 16MB 0x0 bootloader.bin 0x8000 partition-table.bin 0xf000 ota_data_initial.bin 0x20000 amoled_media.bin
    } else {
        python -m esptool --chip esp32s3 --port $Port --baud 460800 --after watchdog-reset write-flash 0x20000 amoled_media.bin
    }
    if ($LASTEXITCODE -ne 0) { throw "Flash failed: $LASTEXITCODE" }
} finally { Pop-Location }
''', encoding='utf-8')
features = {
    '0.2.0': '深色卡片首页、真实电量、图片查看和音乐播放。',
    '0.3.0': '中文界面、全屏播放、左右滑动、随机续播和音量控制。480×480 测试视频实测约 24 帧/秒。',
    '0.4.0': '中文全屏播放器新增小智配网、本地试音和按键对话。实机通过联网与测试回复播放。\n'
             '首次对话如显示绑定码，请先在小智控制台完成绑定。\n'
             '480×480 测试视频实测 24.001 帧/秒，240 帧全部呈现，超时 0 帧。',
    '0.5.0': '深色中文音乐页支持封面、进度、音量与歌单选曲。\n'
             '视频轻点显示可拖动进度与播放暂停，相册轻点显示文件信息。\n'
             'TF 卡在 SDMMC 挂载失败时会尝试 SPI 兼容模式。',
    '0.6.0': '小智助手新增双侧聊天气泡，显示服务端返回的语音识别结果与播报文字。\n'
             '支持上下滚动回看，聊天记录保留在页面内存中。\n'
             '点击小智页的配网，用手机连接屏幕上显示的热点并打开 http://192.168.4.1 设置无线网络。',
    '0.6.1': '小智保留滚动聊天，手机配网新增系统登录页跳转。\n'
             '请连屏幕当前显示的热点，点系统配网通知；也可在浏览器打开 http://192.168.4.1。',
    '0.7.0': '视频控制栏改为预绘制，播放时仅在帧间余量内更新进度。AVI 优先按文件索引打开。\n'
             '480×480 短样片实测约 24 帧/秒，调出控件及暂停定位恢复测试均无超时帧。\n'
             '十分钟样片实测 24.000 帧/秒，14,400 帧全部传输，超时 0 帧。',
    '0.7.1': '视频在画面变化区域较小时合并为一次局部写屏，缩短新旧像素交替的时间。\n'
             '大面积变化及控制栏切换仍使用全屏更新。',
    '0.7.2': '相册、视频和音乐支持删除当前文件。确认框显示完整文件名，点「确认删除」后才从 TF 卡移除。',
    '0.7.3': '相册、音乐页及歌单支持显示中文文件名，过长的标题会显示省略号。\n'
             '改善坏文件提示，USB 素材传输支持中文文件名。',
    '0.8.0': '视频返回首页时在后台回收播放资源，控制栏新增音量条。\n'
             '音乐支持随机、列表循环、单曲循环，使用按键或歌单切歌。\n'
             '小智在设备上保存最近聊天，部分页面加入短淡入效果。',
    '0.8.1': '视频音量条移到右侧并改为竖向，拖进度和音量时由对应滑块独立处理。\n'
             '音乐、小智、实用工具和设置改用更明显的淡入。',
    '0.8.2': '返回首页时淡出，相册和视频入口加入淡入。视频使用首帧和离开时的定格画面做转场。',
    '0.8.3': '相册和视频改用 AMOLED 面板亮度做转场，减少渐变过程中反复刷整屏产生的亮暗分界。',
    '0.8.4': '短按 GPIO18（KEY3）切换熄屏和亮屏。音乐页熄屏后继续播放，熄屏期间停用触摸。',
    '0.8.5': '系统设置可调相册轮播间隔与播放顺序。默认每 5 秒随机换图，设置重启后保留。',
    '0.9.0': '音乐支持拖动进度定位，小智支持调节音量和屏幕亮度。系统设置新增闲置自动关机。',
    '0.9.1': '首页根据 AXP2101 的充电完成状态显示「已充满」，百分比仍取自电源芯片的电量估算值。',
    '0.9.2': '媒体索引不再限制文件数量，随卡内文件数按 64 条一块扩到 PSRAM。\n'
             '系统设置新增「视频切换顺序」，可选按文件名顺序或随机切换，左右滑动和自动续播都遵循该设置。\n'
             '修复视频播放中拖动音量条只有第一次会更新画面的问题，音量条改为跟随手指逐帧重绘。\n'
             '小智点一次「开始对话」后可连续多轮对话，停顿约 0.7 秒自动提交，无人说话 15 秒后结束。\n'
             '显示总线从 40 MHz 提到 80 MHz，整屏写入从约 27 毫秒降到约 18 毫秒，撕裂带更窄。',
    '0.9.3': '修复小智点「开始对话」后还没说话就跳到「正在等待小智回复」的问题。\n'
             '原因是打开麦克风并设置输入增益时的满量程爆音被当成了说话，采集 0.8 秒就提交了空音频。\n'
             '现在开机后先丢弃 6 帧启动瞬态，并要求连续 2 帧超过门限、累计 240 毫秒以上才算说话。\n'
             '说话门限改为跟随环境底噪（3 倍底噪，最低 120），替代原先的固定门限；\n'
             '等待窗口结束时若录到的最大音量明显高于底噪，仍会提交给服务端判断，不再丢掉小声说话。\n'
             '没人说话时等待窗口从 15 秒缩短到 12 秒，首次对话无人开口就直接结束，不再干等两轮。\n'
             '补齐 UI 字库，修复「了、切、顿、着」等新增文案显示成方框的问题，并新增字库覆盖校验脚本。',
    '0.9.9': '放大天气页面的温度和预报文字。阅读器可在 18、22、26 三档字号间切换并记住选择。\n'
             '系统设置改为单列滚动，设置与工具的返回按钮移到左上角，扩大各页面的返回触摸范围。',
    '0.9.10': '首页底栏显示天气摘要，点整条打开五天预报。过期缓存标为「待更新」。',
    '0.9.11': '阅读器分段读取长 TXT，为每本书分别保存进度。媒体网格和歌单支持查找。\n'
              '「工具/娱乐」新增文件管理和录音备忘。',
    '0.9.12': '移除 PXA 入口、安装与运行器、文件打开及 USB 传输支持。\n'
              '保留原生小智像素人物、房间背景、字幕、聊天记录、手机配网与设备控制。\n'
              '「工具/娱乐」新增原生大肥鱼宠物：待机、点击回应、喂食、玩耍、睡觉与唤醒，\n'
              '饱食/心情/精力/好感和等级进度保存在 NVS，离线时按 RTC 时间衰减。\n'
              '动画使用 TF 卡 /sdcard/pet 下的 PET1 帧包，不占 Flash、不依赖音频。',
}
shutil.copy2(root / 'firmware/main/fonts/OFL.txt', release / 'OFL.txt')
(release / '说明.txt').write_text(f'''AMOLED Media {version} 功能原型
适用设备：微雪 ESP32-S3-Touch-AMOLED-2.16，16 MB Flash 与 8 MB PSRAM。

{features[version]}
镜像类型：{'静音测试版；音乐和小智也不会发声，已上板验证界面。' if args.quiet else '正常音频版；编译通过，本轮未烧录或进行有声验证。'}
抗撕裂尚待硬件同步验证。

电脑已安装 Python 与 esptool 5.6.0 时，在此目录执行：
.\\flash.ps1 -Port COM6

默认仅更新应用固件，保留现有分区和 NVS。仅空白设备或需重建分区时使用 -Full。
此包不包含原固件备份，也不包含用户 TF 卡文件。
演示素材由固件单独写入 TF 卡 MediaDemo 目录，同名现有文件保留。
宠物动画包在 test-media/pet，上传到 TF 卡 /sdcard/pet 后才会显示角色动画：
python tools/send_pet_assets.py --port COM6
未上传时宠物页显示占位形象，互动与存档仍可使用。
manifest.json 记录各文件的烧录地址、大小与 SHA256。
''', encoding='utf-8')
if (build / 'amoled_media.elf').is_file():
    shutil.copy2(build / 'amoled_media.elf', release / 'amoled_media.elf')
archive = root / 'releases' / f'AMOLED-Media-{version}{"-quiet" if args.quiet else ""}.zip'
with zipfile.ZipFile(archive, 'w', zipfile.ZIP_DEFLATED) as package:
    for file in sorted(release.iterdir()):
        package.write(file, arcname=file.name)
print(archive.resolve())
print('Application SHA256:', manifest['files']['amoled_media.bin']['sha256'])
