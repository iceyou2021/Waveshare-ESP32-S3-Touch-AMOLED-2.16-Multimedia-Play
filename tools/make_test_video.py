"""Generate an owned 24 fps motion clip with unique frame numbers and PCM audio."""
import argparse
import subprocess
import sys
from pathlib import Path
from PIL import Image,ImageDraw,ImageFont

root=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(root/'external/media-tools'))
import imageio_ffmpeg
parser=argparse.ArgumentParser()
parser.add_argument('--seconds',type=int,default=10)
parser.add_argument('--output',type=Path,default=root/'test-media/motion24.avi')
args=parser.parse_args()
if args.output.exists(): parser.error('Output already exists')
args.output.parent.mkdir(parents=True,exist_ok=True)
font=ImageFont.truetype(str(root/'external/fonts/NotoSansSC[wght].ttf'),26)
command=[imageio_ffmpeg.get_ffmpeg_exe(),'-v','error','-n','-f','rawvideo','-pix_fmt','rgb24',
    '-s','480x480','-r','24','-i','pipe:0','-f','lavfi','-i','sine=frequency=660:sample_rate=16000',
    '-t',str(args.seconds),'-c:v','mjpeg','-q:v','8','-pix_fmt','yuvj420p',
    '-c:a','pcm_s16le','-ac','1',str(args.output)]
process=subprocess.Popen(command,stdin=subprocess.PIPE)
try:
    for number in range(args.seconds*24):
        image=Image.new('RGB',(480,480),'#08121d')
        draw=ImageDraw.Draw(image)
        draw.text((30,18),'视频测试　24 帧/秒',font=font,fill='#dbeaf5')
        for y in range(90,360,18):
            for x in range(0,480,18):
                color='#849dad' if ((x//18+y//18+number//8)&1) else '#142b40'
                draw.rectangle((x,y,x+17,y+17),fill=color)
        position=(number*11)%480
        draw.rectangle((position,90,position+9,359),fill='#62d9b5')
        draw.ellipse(((number*7)%420,190,(number*7)%420+58,248),fill='#639eea')
        draw.text((30,386),f'第 {number:03d} 帧 / {args.seconds*24}',font=font,fill='white')
        process.stdin.write(image.tobytes())
finally:
    process.stdin.close()
if process.wait()!=0: raise RuntimeError('Video generation failed')
print(args.output.resolve(),args.output.stat().st_size)
