"""Convert media to the formats supported by AMOLED Media."""

import re
import struct
import subprocess
from pathlib import Path
from tempfile import TemporaryDirectory

# Frame count is no longer limited: the firmware sizes its chunk index from the
# file, so the only hard bound left is the 32-bit RIFF size field of the AVI
# container. Frame size keeps the firmware's own ceiling (media_video.c MAX_JPEG)
# so a profile the board can play never produces a file it then refuses to open.
MAX_RIFF_BYTES = 0x7fffffff
DEVICE_MAX_SIDE = 480
DEVICE_MAX_FPS = 30
DEVICE_MAX_FRAME_BYTES = 256 * 1024
MIN_SIDE, MAX_SIDE = 16, 4096
MIN_FPS, MAX_FPS = 1, 240
DEFAULT_SIZE = 480
DEFAULT_FPS = 24
IMAGE_SUFFIXES = {".jpg", ".jpeg", ".png"}


def parse_resolution(text):
    """Read "480 × 480" style input, rejecting values the container cannot hold."""
    numbers = re.findall(r"\d+", str(text))
    if not numbers:
        raise ValueError(f"请填写分辨率，例如 {DEFAULT_SIZE} × {DEFAULT_SIZE}。")
    width = int(numbers[0])
    height = int(numbers[1]) if len(numbers) > 1 else width
    for value in (width, height):
        if not MIN_SIDE <= value <= MAX_SIDE:
            raise ValueError(f"分辨率的宽和高都需要在 {MIN_SIDE}–{MAX_SIDE} 之间。")
    # MJPG at yuvj420p needs even dimensions; drop the last pixel instead of failing.
    return width - width % 2, height - height % 2


def parse_fps(text):
    numbers = re.findall(r"\d+", str(text))
    if not numbers:
        raise ValueError(f"请填写帧率，例如 {DEFAULT_FPS}。")
    fps = int(numbers[0])
    if not MIN_FPS <= fps <= MAX_FPS:
        raise ValueError(f"帧率需要在 {MIN_FPS}–{MAX_FPS} 之间。")
    return fps


def device_profile(width, height, fps):
    """True when the output fits what the firmware accepts."""
    return width <= DEVICE_MAX_SIDE and height <= DEVICE_MAX_SIDE and fps <= DEVICE_MAX_FPS


def filter_chain(fps, width, height):
    """Fit the source inside the target frame, keeping aspect ratio and centering it."""
    return (
        f"fps={fps},"
        f"scale=w='max(2,trunc(min({width},{height}*dar)/2)*2)':"
        f"h='max(2,trunc(min({height},{width}/dar)/2)*2)',"
        f"pad={width}:{height}:(ow-iw)/2:(oh-ih)/2,setsar=1"
    )


class ConversionCancelled(Exception):
    pass


def profile(ffmpeg, source, quality, seconds=None, fps=DEFAULT_FPS,
            width=DEFAULT_SIZE, height=DEFAULT_SIZE):
    command = [
        str(ffmpeg), "-hide_banner", "-nostdin", "-n", "-i", str(source),
        "-map", "0:V:0", "-map", "0:a:0?", "-map_metadata", "-1", "-map_chapters", "-1",
        "-vf", filter_chain(fps, width, height),
        "-c:v", "mjpeg", "-q:v", str(quality), "-pix_fmt", "yuvj420p",
        "-c:a", "pcm_s16le", "-ar", "16000", "-ac", "1",
    ]
    if seconds is not None:
        command.extend(("-t", str(seconds)))
    return command


def inspect_avi(path, width, height, fps, cancel=None, max_frame=None):
    """Check the RIFF limits and stream profile of the encoded file."""
    with path.open("rb") as file:
        header = file.read(12)
        if len(header) != 12 or header[:4] != b"RIFF" or header[8:] != b"AVI ":
            raise ValueError("输出不是可播放的 AVI 文件。")
        end = struct.unpack_from("<I", header, 4)[0] + 8
        if end != path.stat().st_size or end > MAX_RIFF_BYTES:
            raise ValueError("输出超过 2 GB，AVI 容器无法保存单个文件。"
                             "请降低分辨率、帧率或画质，或缩短转换范围。")
        streams = []
        counts = [0, 0]

        def read_chunks(start, limit, stream=None, movie=False):
            while start + 8 <= limit:
                if cancel is not None and cancel.is_set():
                    raise ConversionCancelled()
                file.seek(start)
                chunk = file.read(8)
                if len(chunk) != 8:
                    raise ValueError("AVI 数据不完整。")
                name, size = struct.unpack("<4sI", chunk)
                data = start + 8
                start = data + size + (size & 1)
                if start > limit:
                    raise ValueError("AVI 数据不完整。")
                if name == b"LIST" and size >= 4:
                    kind = file.read(4)
                    if kind == b"strl":
                        streams.append({})
                        read_chunks(data + 4, data + size, streams[-1])
                    elif kind in (b"hdrl", b"movi", b"rec "):
                        read_chunks(data + 4, data + size, movie=movie or kind == b"movi")
                elif stream is not None and name == b"strh" and size >= 32:
                    info = file.read(32)
                    stream["kind"] = info[:4]
                    stream["clock"] = struct.unpack_from("<II", info, 20)
                elif stream is not None and name == b"strf":
                    stream["format"] = file.read(min(size, 40))
                elif movie and name in (b"00dc", b"00db"):
                    if not size:
                        raise ValueError("AVI 数据不完整。")
                    if max_frame is not None and size > max_frame:
                        raise ValueError(
                            f"第 {counts[0] + 1} 帧画面 {size / 1024:.0f} KB，超过开发板 "
                            f"{max_frame // 1024} KiB 的解码缓冲。请把画质调向「流畅优先」，"
                            "或降低分辨率。")
                    counts[0] += 1
                elif movie and name == b"01wb":
                    if size % 2:
                        raise ValueError("音轨数据不完整。")
                    counts[1] += 1

        read_chunks(12, end)

    if not counts[0]:
        raise ValueError("视频没有有效画面。")
    if not 1 <= len(streams) <= 2 or streams[0].get("kind") != b"vids":
        raise ValueError("视频流布局与开发板不兼容。")
    scale, rate = streams[0].get("clock", (0, 0))
    video = streams[0].get("format", b"")
    if len(video) < 20 or not scale or rate != scale * fps or (
        struct.unpack_from("<ii", video, 4) != (width, height) or video[16:20] != b"MJPG"
    ):
        raise ValueError("输出画面规格校验失败。")
    if len(streams) == 2:
        audio = streams[1].get("format", b"")
        if len(audio) < 16 or streams[1].get("kind") != b"auds" or (
            struct.unpack_from("<HHI", audio) != (1, 1, 16000)
            or struct.unpack_from("<H", audio, 14)[0] != 16
        ):
            raise ValueError("输出音轨规格校验失败。")
    return counts[0]


def _publish(staged, source, output, cancel):
    # Keep the source name: no _AMOLED24/_AMOLED480 suffix. If that name is
    # already taken, append _2, _3 ... so an existing file is never overwritten.
    stem = source.stem[:76].rstrip(" .")
    number = 1
    while not cancel.is_set():
        unique = stem if number == 1 else f"{stem}_{number}"
        destination = output / f"{unique}{staged.suffix}"
        if not destination.exists():
            try:
                # On Windows rename fails atomically if another job used the same name.
                return staged.rename(destination)
            except FileExistsError:
                pass
        number += 1
    raise ConversionCancelled()


def convert_file(ffmpeg, source, output, quality, seconds, cancel, progress, process_changed,
                 fps=DEFAULT_FPS, width=DEFAULT_SIZE, height=DEFAULT_SIZE):
    """Encode one AVI and publish it only after checking the requested profile."""
    if cancel.is_set():
        raise ConversionCancelled()
    width -= width % 2
    height -= height % 2
    max_frame = DEVICE_MAX_FRAME_BYTES if device_profile(width, height, fps) else None
    with TemporaryDirectory(prefix=".amoled24-", dir=output) as temporary:
        work = Path(temporary)
        staged = work / "video.avi"
        command = profile(ffmpeg, source, quality, seconds, fps, width, height)
        command.extend(("-loglevel", "error", "-nostats", "-progress", "pipe:1", str(staged)))
        error_file = work / "ffmpeg.txt"
        with error_file.open("wb") as errors:
            with subprocess.Popen(
                command, stdout=subprocess.PIPE, stderr=errors, text=True,
                encoding="utf-8", errors="replace", creationflags=subprocess.CREATE_NO_WINDOW,
            ) as process:
                process_changed(process)
                try:
                    for line in process.stdout:
                        if cancel.is_set():
                            break
                        if line.startswith("out_time=") and re.match(r"out_time=\d+:\d+:\d+", line):
                            progress(line.strip().split("=", 1)[1].split(".", 1)[0])
                    if cancel.is_set() and process.poll() is None:
                        process.terminate()
                    code = process.wait()
                finally:
                    process_changed(None)
        if cancel.is_set():
            raise ConversionCancelled()
        if code:
            detail = error_file.read_bytes()[-3000:].decode("utf-8", "replace").strip()
            raise ValueError("视频无法转换。请检查源文件是否能正常播放。\n" + detail)

        inspect_avi(staged, width, height, fps, cancel, max_frame)
        return _publish(staged, source, output, cancel)


def convert_image(source, output, image_format, crop, cancel,
                  width=DEFAULT_SIZE, height=DEFAULT_SIZE):
    """Fit a still image to the target frame, honoring the source orientation and alpha."""
    from PIL import Image, ImageOps

    if cancel.is_set():
        raise ConversionCancelled()
    width -= width % 2
    height -= height % 2
    size = (width, height)
    with TemporaryDirectory(prefix=".amoled-image-", dir=output) as temporary:
        try:
            with Image.open(source, formats=("JPEG", "PNG")) as original:
                if image_format is None:
                    image_format = original.format
                image = ImageOps.exif_transpose(original).convert("RGBA")
        except (OSError, Image.DecompressionBombError, ValueError) as error:
            raise ValueError("无法读取图片，请检查文件是否为有效的 JPG 或 PNG。") from error

        if cancel.is_set():
            raise ConversionCancelled()
        if crop:
            image = ImageOps.fit(image, size, Image.Resampling.LANCZOS)
        else:
            image = ImageOps.pad(image, size, Image.Resampling.LANCZOS, color=(0, 0, 0, 0))

        if image_format == "JPEG":
            staged = Path(temporary) / "image.jpg"
            background = Image.new("RGB", size, "black")
            background.paste(image, mask=image.getchannel("A"))
            background.save(staged, quality=92, subsampling=2, progressive=False)
        else:
            staged = Path(temporary) / "image.png"
            image.save(staged)
        return _publish(staged, source, output, cancel)
