"""Apply the initial Chinese UI translations without changing file names or logs."""
from pathlib import Path
root = Path(__file__).resolve().parents[1] / 'firmware/main'
translations = {
 'Back to home':'返回首页','Xiaozhi AI':'小智助手','Voice assistant':'语音助手',
 'Available in a future update':'语音功能将在后续版本开放','Tools':'实用工具',
 'Display test  /  10 seconds':'屏幕测试　10 秒',
 'Shows moving stripes, then returns home.':'显示动态条纹，结束后自动返回首页',
 'Sound demo':'声音演示','Settings':'系统设置','Display brightness':'屏幕亮度',
 'Battery status updates automatically.':'电量与充电状态会自动更新',
 'Media':'多媒体','MEDIA LIBRARY':'多媒体中心','%u images':'%u 张图片','%u tracks':'%u 首音乐',
 'Photos':'相册','Video':'视频','Music':'音乐','Library':'本地视频','Voice':'智能对话',
 'Utilities':'日常工具','Device':'亮度设置','TF card ready  |  Local media':'存储卡已就绪　·　本地播放',
 'Insert a TF card to get started':'请插入存储卡后使用','USB':'外接供电','EXT':'外接供电',
 'Back':'返回','Home':'首页','Previous':'上一项','Next':'下一项',
 'Unsupported image or image exceeds 1 megapixel':'图片格式不支持，或图片超过一百万像素',
 'Opening...':'正在打开…','Play / Pause':'播放／暂停','Stop':'停止',
 'Audio unavailable':'音频暂不可用','Cannot open file':'无法打开文件','Cannot start playback':'无法开始播放',
 'AVI playback is under development':'视频功能正在准备中','TF card unavailable':'存储卡不可用',
 'No matching files. Use pictures / music / videos folders.':'暂无对应文件，请将素材放入相册、音乐或视频目录',
 '%u files | MP3 WAV JPG PNG AVI':'共 %u 个文件',
 'Unsupported or damaged audio file':'音频不支持或文件已损坏','Playing':'正在播放','Paused':'已暂停','Stopped':'已停止',
 'Speaker codec unavailable':'扬声器不可用','Tone %s':'声音测试：%s',
 'Sound test %s':'声音测试：%s','complete':'已完成','failed':'失败',
 'Frame allocation failed':'图像内存不足','DMA allocation failed':'显示内存不足',
 'Running display test for 10 seconds...':'正在测试屏幕，请稍候…',
 'Display %.2f fps | late %u | %.1f ms':'屏幕 %.2f 帧/秒｜超时 %u｜%.1f 毫秒',
}
for name in ('home_ui.c','media_ui.c','app_main.c'):
    path = root / name
    text = path.read_text(encoding='utf-8')
    for original, translated in translations.items():
        text = text.replace('"' + original + '"', '"' + translated + '"')
    if name in ('home_ui.c','media_ui.c'):
        text = '#include "ui_fonts.h"\n' + text if '#include "ui_fonts.h"' not in text else text
        for size in (12,16,20,24,28):
            text = text.replace('&lv_font_montserrat_' + str(size), '&ui_font_' + str(size))
    path.write_text(text, encoding='utf-8')
