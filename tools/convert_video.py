"""Convert a local video to the board's initial AVI/MJPEG/PCM profile."""
import argparse
import shutil
import subprocess
import sys
from pathlib import Path
from video_conversion import profile

parser=argparse.ArgumentParser(description='转换为开发板可播放的全屏视频，保持画面比例，空余区域补黑边')
parser.add_argument('source',type=Path)
parser.add_argument('output',type=Path)
parser.add_argument('--quality',type=int,default=8,choices=range(2,21),metavar='2..20')
parser.add_argument('--seconds',type=float,default=600,help='最多转换的秒数，默认600，最高800')
args=parser.parse_args()
if not args.source.is_file(): parser.error('找不到源视频')
if args.output.exists(): parser.error('输出文件已存在，请换一个文件名')
if args.output.suffix.lower()!='.avi': parser.error('输出扩展名需要为 .avi')
if not 0<args.seconds<=800: parser.error('时长应在0到800秒之间')
ffmpeg=shutil.which('ffmpeg')
if not ffmpeg:
    sys.path.insert(0,str(Path(__file__).resolve().parents[1]/'external/media-tools'))
    try:
        import imageio_ffmpeg
        ffmpeg=imageio_ffmpeg.get_ffmpeg_exe()
    except ImportError:
        parser.error('请先安装 FFmpeg，或安装 imageio-ffmpeg')
args.output.parent.mkdir(parents=True,exist_ok=True)
command=profile(ffmpeg,args.source,args.quality,args.seconds)+[str(args.output)]
subprocess.run(command,check=True)
print('转换完成：',args.output.resolve())
print('请放入存储卡根目录或 videos 目录；复杂素材仍需实测帧率。')
