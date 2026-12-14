"""Generate a long, cheap-to-encode motion clip for player instrumentation.

The clip is small on purpose: it is pushed to the card over the USB transfer
channel, so every megabyte costs transfer time.  A coarse moving pattern still
exercises the full decode/present path at a steady frame rate.
"""
import argparse
import subprocess
import sys
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

root = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(root / 'external/media-tools'))
import imageio_ffmpeg

parser = argparse.ArgumentParser()
parser.add_argument('--seconds', type=int, default=20)
parser.add_argument('--fps', type=int, default=24)
parser.add_argument('--output', type=Path, default=root / 'test-media' / 'sync10m.avi')
args = parser.parse_args()

args.output.parent.mkdir(parents=True, exist_ok=True)
font = ImageFont.truetype(str(root / 'external/fonts/NotoSansSC[wght].ttf'), 30)
total = args.seconds * args.fps
command = [imageio_ffmpeg.get_ffmpeg_exe(), '-v', 'error', '-y', '-f', 'rawvideo',
           '-pix_fmt', 'rgb24', '-s', '480x480', '-r', str(args.fps), '-i', 'pipe:0',
           '-f', 'lavfi', '-i', 'sine=frequency=660:sample_rate=16000',
           '-t', str(args.seconds), '-c:v', 'mjpeg', '-q:v', '14', '-pix_fmt', 'yuvj420p',
           '-c:a', 'pcm_s16le', '-ac', '1', str(args.output)]
process = subprocess.Popen(command, stdin=subprocess.PIPE)
try:
    for number in range(total):
        image = Image.new('RGB', (480, 480), '#08121d')
        draw = ImageDraw.Draw(image)
        # A slow horizontal sweep keeps the picture changing without detail that
        # would inflate the JPEG size.
        sweep = (number * 6) % 480
        draw.rectangle((0, 300, 479, 379), fill='#142b40')
        draw.rectangle((sweep, 300, min(479, sweep + 60), 379), fill='#62d9b5')
        draw.rectangle((40, 40, 440, 240), outline='#3f6d92', width=3)
        radius = 40 + (number * 3) % 80
        draw.ellipse((240 - radius, 140 - radius, 240 + radius, 140 + radius), fill='#639eea')
        draw.text((40, 400), f'{number:04d} / {total}', font=font, fill='#dbeaf5')
        process.stdin.write(image.tobytes())
finally:
    process.stdin.close()
if process.wait() != 0:
    raise RuntimeError('Video generation failed')
print(args.output.resolve(), args.output.stat().st_size)
