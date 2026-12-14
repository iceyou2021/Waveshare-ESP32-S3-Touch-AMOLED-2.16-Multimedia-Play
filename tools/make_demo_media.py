"""Generate owned calibration assets for real device playback tests."""
import math
import struct
import subprocess
import sys
import wave
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'external/media-tools'))
import imageio_ffmpeg

out = ROOT / 'firmware/main/assets'
out.mkdir(parents=True, exist_ok=True)
font = ImageFont.truetype('C:/Windows/Fonts/arial.ttf', 30)
small = ImageFont.truetype('C:/Windows/Fonts/arial.ttf', 20)

def frame(number):
    image = Image.new('RGB', (480, 480), '#10151e')
    draw = ImageDraw.Draw(image)
    colors = ['#ff5555', '#ffaa44', '#ffee55', '#44cc88', '#55aaff', '#aa77ee']
    for i, color in enumerate(colors):
        draw.rectangle((i * 80, 90, i * 80 + 79, 220), fill=color)
    draw.text((38, 26), 'AMOLED MEDIA TEST', font=font, fill='white')
    draw.text((38, 244), f'480 x 480  |  Frame {number:03d}', font=small, fill='white')
    for y in range(292, 424, 12):
        for x in range(28, 452, 12):
            if (x // 12 + y // 12) % 2:
                draw.rectangle((x, y, x + 10, y + 10), fill='#53687f')
    x = 30 + number * 8 % 370
    draw.ellipse((x, 330, x + 48, 378), fill='#ffffff')
    draw.text((38, 440), 'Local playback calibration', font=small, fill='#aabbd0')
    return image

image = frame(0)
image.save(out / 'demo.jpg', quality=88, progressive=False)
image.save(out / 'demo.png')
rate = 16000
with wave.open(str(out / 'demo.wav'), 'wb') as audio:
    audio.setparams((2, 2, rate, rate * 3, 'NONE', 'not compressed'))
    samples = bytearray()
    for p in range(rate * 3):
        frequency = [440, 523.25, 659.25, 784, 659.25][min(4, p * 5 // (rate * 3))]
        envelope = min(1.0, p / 800, (rate * 3 - p) / 800)
        value = int(6000 * envelope * math.sin(2 * math.pi * frequency * p / rate))
        samples.extend(struct.pack('<hh', value, value))
    audio.writeframes(samples)
ffmpeg = imageio_ffmpeg.get_ffmpeg_exe()
subprocess.run([ffmpeg, '-v', 'error', '-y', '-i', str(out / 'demo.wav'),
    '-ar', '44100', '-ac', '2', '-b:a', '96k', str(out / 'demo.mp3')], check=True)
command = [ffmpeg, '-v', 'error', '-y', '-f', 'rawvideo', '-pix_fmt', 'rgb24',
    '-s', '480x480', '-r', '24', '-i', 'pipe:0', '-i', str(out / 'demo.wav'),
    '-c:v', 'mjpeg', '-q:v', '5', '-pix_fmt', 'yuvj420p', '-c:a', 'pcm_s16le',
    '-ar', '16000', '-ac', '1', '-shortest', str(out / 'demo.avi')]
process = subprocess.Popen(command, stdin=subprocess.PIPE)
try:
    for number in range(48):
        process.stdin.write(frame(number).tobytes())
finally:
    process.stdin.close()
if process.wait() != 0:
    raise RuntimeError('AVI generation failed')
for asset in out.iterdir():
    print(asset.name, asset.stat().st_size)
