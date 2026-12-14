"""Build PET1 animation packs for the native desktop-pet page.

Source: https://github.com/PC2005-cloud/dsh-pet at commit
5861a425737c5f5e435493f3228bac8debd4c7ea (CC BY-NC-SA 4.0).
The upstream webm clips are 640x360 / 24 fps / 10 s on a black background.
We crop the centred square, scale to 256x256, quantise every clip against one
shared 256-entry palette and zlib-compress each indexed frame. The firmware
mmaps nothing: it seeks to a frame, inflates it and expands the palette into an
RGB565 LVGL image. Black is pinned to palette index 0 so the surrounding AMOLED
panel stays truly off.

Usage:
    python tools/make_pet_assets.py --zip <dsh-pet-commit.zip> --out test-media/pet
    python tools/make_pet_assets.py --src <dir-with-webm> --out test-media/pet
"""
import argparse
import hashlib
import json
import shutil
import struct
import subprocess
import tempfile
import zipfile
import zlib
from pathlib import Path

from PIL import Image

WIDTH = HEIGHT = 256
FPS = 8
CROP = 'crop=340:340:150:10,scale=256:256:flags=lanczos,fps=8'
# output name, upstream clip (without .webm), frames kept
CLIPS = [
    ('idle',     '待机呼吸休闲',          80),
    ('wave',     '点击回应-元气挥手',      40),
    ('happy',    '点击回应-开心跃动',      40),
    ('tickle',   '点击回应-挠痒咯咯笑',    40),
    ('feed',     '大口吃零食',            48),
    ('sleep_in', '睡觉-开始',             40),
    ('sleep',    '睡觉-循环',             80),
    ('wake',     '睡觉-起来',             40),
    ('dance',    '轻快摇摆舞',            64),
    ('think',    '深度思考碎碎念',         64),
]
UPSTREAM_PREFIX = 'dsh-pet-5861a425737c5f5e435493f3228bac8debd4c7ea/dsh-pet/assets/webm/'
COMMIT = '5861a425737c5f5e435493f3228bac8debd4c7ea'


def ffmpeg_frames(path, count):
    cmd = ['ffmpeg', '-v', 'error', '-i', str(path), '-vf', CROP,
           '-frames:v', str(count), '-pix_fmt', 'rgb24', '-f', 'rawvideo', 'pipe:1']
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE)
    size = WIDTH * HEIGHT * 3
    frames = []
    try:
        while len(frames) < count:
            raw = proc.stdout.read(size)
            if len(raw) < size:
                break
            frames.append(Image.frombytes('RGB', (WIDTH, HEIGHT), raw))
    finally:
        proc.stdout.close()
        proc.wait()
    return frames


def rgb565(r, g, b):
    return ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)


def build_palette(sample_frames):
    # One shared palette for every clip keeps the code simple and avoids colour
    # popping when the firmware switches animations.
    sheet = Image.new('RGB', (WIDTH * 4, HEIGHT * ((len(sample_frames) + 3) // 4)))
    for index, frame in enumerate(sample_frames):
        sheet.paste(frame, ((index % 4) * WIDTH, (index // 4) * HEIGHT))
    quant = sheet.quantize(colors=255, method=Image.Quantize.MEDIANCUT, dither=Image.Dither.NONE)
    colors = list(quant.getpalette()[:255 * 3])
    palette = [(0, 0, 0)] + [tuple(colors[i:i + 3]) for i in range(0, len(colors), 3)]
    palette += [(0, 0, 0)] * (256 - len(palette))
    pal_img = Image.new('P', (1, 1))
    pal_img.putpalette([c for rgb in palette for c in rgb])
    return palette, pal_img


def encode_pack(path, frames, palette, palette_img, fps):
    # Every palette entry that is visually black is folded into index 0, so the
    # surrounding pixels become exactly RGB565 0x0000 and the AMOLED stays off.
    black_table = bytes(0 if max(c) < 34 else i for i, c in enumerate(palette))
    compressed = []
    for frame in frames:
        indexed = frame.quantize(palette=palette_img, dither=Image.Dither.NONE)
        compressed.append(zlib.compress(indexed.tobytes().translate(black_table), 6))
    palette565 = struct.pack('<256H', *[rgb565(*c) for c in palette])
    header_size = 16 + 512 + 4 * len(frames)
    offsets = []
    cursor = header_size
    for blob in compressed:
        offsets.append(cursor)
        cursor += 4 + len(blob)
    with path.open('wb') as out:
        # 16-byte header: magic(4) w(2) h(2) frames(1) fps(1) reserved(2)
        # max_compressed_frame(4). Palette follows at 16, offsets at 528.
        # frames is one byte: every clip stays well below 255 frames.
        out.write(struct.pack('<4sHHBB2xI', b'PET1', WIDTH, HEIGHT, len(frames), fps,
                              max(len(b) for b in compressed)))
        out.write(palette565)
        out.write(struct.pack('<%dI' % len(frames), *offsets))
        for blob in compressed:
            out.write(struct.pack('<I', len(blob)))
            out.write(blob)
    return sum(len(b) for b in compressed)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--zip', help='downloaded dsh-pet commit zip')
    ap.add_argument('--src', help='directory containing the upstream webm clips')
    ap.add_argument('--out', default='test-media/pet')
    args = ap.parse_args()
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)

    work = None
    if args.src:
        src = Path(args.src)
    else:
        work = Path(tempfile.mkdtemp(prefix='pet-webm-'))
        src = work
        archive = Path(args.zip) if args.zip else Path(
            r'C:\Users\iceyou\AppData\Local\Temp\dsh-pet-5861.zip')
        with zipfile.ZipFile(archive) as z:
            for name, clip, _count in CLIPS:
                member = UPSTREAM_PREFIX + clip + '.webm'
                if member not in z.namelist():
                    raise SystemExit('missing upstream clip: ' + member)
                with z.open(member) as f, (work / (name + '.webm')).open('wb') as dst:
                    shutil.copyfileobj(f, dst)

    try:
        sample = []
        for name, clip, count in CLIPS:
            path = src / (name + '.webm') if work else src / (clip + '.webm')
            frames = ffmpeg_frames(path, min(count, 6))
            sample.extend(frames[::2])
        palette, pal_img = build_palette(sample)
        print('shared palette ready: %d sample frames' % len(sample), flush=True)

        manifest = {'format': 'PET1', 'width': WIDTH, 'height': HEIGHT, 'fps': FPS,
                    'upstream': 'https://github.com/PC2005-cloud/dsh-pet',
                    'commit': COMMIT, 'license': 'CC-BY-NC-SA-4.0', 'files': {}}
        for name, clip, count in CLIPS:
            path = src / (name + '.webm') if work else src / (clip + '.webm')
            frames = ffmpeg_frames(path, count)
            if len(frames) < 8:
                raise SystemExit('too few frames decoded for %s: %d' % (name, len(frames)))
            target = out / (name + '.pet')
            raw = encode_pack(target, frames, palette, pal_img, FPS)
            digest = hashlib.sha256(target.read_bytes()).hexdigest()
            manifest['files'][target.name] = {'clip': clip, 'frames': len(frames),
                                              'size': target.stat().st_size,
                                              'compressed_pixels': raw, 'sha256': digest}
            print('  %-10s %3d frames  %7d B  (pixels %7d B)' %
                  (name, len(frames), target.stat().st_size, raw), flush=True)
            if name == 'idle':
                indexed = frames[0].quantize(palette=pal_img, dither=Image.Dither.NONE)
                preview = Image.frombytes('P', (WIDTH, HEIGHT),
                                          indexed.tobytes().translate(
                                              bytes(0 if max(c) < 34 else i
                                                    for i, c in enumerate(palette))))
                preview.putpalette([c for rgb in palette for c in rgb])
                preview.convert('RGB').save(out.parent / 'pet-idle-preview.png')
        (out / 'manifest.json').write_text(
            json.dumps(manifest, ensure_ascii=False, indent=2) + '\n', encoding='utf-8')

        notice = (Path(__file__).resolve().parents[1] /
                  'docs/大肥鱼素材来源/NOTICE.txt').read_text(encoding='utf-8')
        (out / 'NOTICE.txt').write_text(
            'PET1 animation packs are derived works of the upstream desktop-pet clips.\n'
            'Repository: https://github.com/PC2005-cloud/dsh-pet\n'
            'Commit: %s\n'
            'License: CC BY-NC-SA 4.0 (non-commercial, share-alike, attribution required).\n'
            'Processing: centre crop 340x340, resize 256x256, 8 fps, shared 256-colour\n'
            'palette, per-frame zlib; generated by tools/make_pet_assets.py.\n'
            'These files live on the TF card (/sdcard/pet) and are NOT embedded in Flash.\n\n'
            '--- upstream NOTICE ---\n%s' % (COMMIT, notice), encoding='utf-8')
        for extra in ('LICENSE-UPSTREAM.txt', 'LICENSE-zlib.txt'):
            shutil.copy2(Path(__file__).resolve().parents[1] / 'docs/大肥鱼素材来源' / extra,
                         out / extra)
        print('output:', out.resolve(), flush=True)
    finally:
        if work:
            shutil.rmtree(work, ignore_errors=True)


if __name__ == '__main__':
    main()
