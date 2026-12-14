"""Standalone Windows converter for AMOLED Media."""

import os
import queue
import subprocess
import sys
import threading
import tkinter as tk
from pathlib import Path
from tkinter import filedialog, messagebox, ttk

from video_conversion import (
    DEFAULT_FPS, DEFAULT_SIZE, IMAGE_SUFFIXES, ConversionCancelled, convert_file,
    convert_image, parse_fps, parse_resolution,
)

try:  # Optional: drag and drop needs the bundled tkdnd extension.
    from tkinterdnd2 import DND_FILES, TkinterDnD
except Exception:  # pragma: no cover - the converter still works without it
    DND_FILES = None
    TkinterDnD = None

TITLE = "AMOLED 媒体转换器"
BACKGROUND = "#0b111a"
PANEL = "#172332"
TEXT = "#edf3fa"
MUTED = "#a3b2c7"
ACCENT = "#68cfb1"
QUALITY = {"标准（推荐）": 8, "流畅优先": 12, "清晰优先": 5}
DURATION = {"整段（单个 AVI）": None, "前 30 秒": 30, "前 60 秒": 60, "前 10 分钟": 600}
IMAGE_FORMAT = {"保持原格式": None, "JPG": "JPEG", "PNG": "PNG"}
IMAGE_FIT = {"保留完整画面": False, "填满屏幕（居中裁切）": True}
RESOLUTIONS = ("480 × 480", "480 × 320", "320 × 480", "320 × 320", "240 × 240",
               "160 × 160", "640 × 480", "960 × 960", "720 × 720", "1280 × 720")
FRAME_RATES = ("24", "30", "15", "12", "20", "25", "48", "60", "10", "8", "5")
MEDIA_TYPES = "*.mp4 *.mov *.mkv *.avi *.webm *.m4v *.wmv *.mpg *.mpeg *.ts *.m2ts"
IMAGE_TYPES = "*.jpg *.jpeg *.png"
VIDEO_SUFFIXES = {suffix.lstrip("*") for suffix in MEDIA_TYPES.split()}
SOURCE_SUFFIXES = VIDEO_SUFFIXES | IMAGE_SUFFIXES


def bundled_file(name):
    return Path(getattr(sys, "_MEIPASS", Path(__file__).parent)) / name


def ffmpeg_path():
    if getattr(sys, "frozen", False):
        return bundled_file("ffmpeg.exe")
    directory = Path(__file__).resolve().parents[1] / "external/media-tools/imageio_ffmpeg/binaries"
    return next(directory.glob("ffmpeg-win-*.exe"), directory / "ffmpeg.exe")


def create_root():
    """Use the drag-and-drop root when the tkdnd extension loaded, else plain Tk."""
    if TkinterDnD is not None:
        try:
            return TkinterDnD.Tk(), True
        except Exception:
            pass
    return tk.Tk(), False


class Converter:
    def __init__(self, root, drag_and_drop=False):
        self.root = root
        self.drag_and_drop = drag_and_drop
        self.files = {}
        self.errors = []
        self.events = queue.Queue()
        self.cancel = threading.Event()
        self.process_lock = threading.Lock()
        self.process = None
        self.running = self.close_when_done = False
        self.directory = tk.StringVar(value=str(Path.home() / "Videos" / "AMOLED24"))
        self.resolution = tk.StringVar(
            value=f"{DEFAULT_SIZE} × {DEFAULT_SIZE}")
        self.frame_rate = tk.StringVar(value=str(DEFAULT_FPS))
        self.quality = tk.StringVar(value=next(iter(QUALITY)))
        self.duration = tk.StringVar(value=next(iter(DURATION)))
        self.image_format = tk.StringVar(value=next(iter(IMAGE_FORMAT)))
        self.image_fit = tk.StringVar(value=next(iter(IMAGE_FIT)))
        self.status = tk.StringVar(
            value="把视频、图片或文件夹拖进窗口，或点「添加」选择文件／文件夹，然后开始转换。"
            if drag_and_drop else "添加视频、图片或文件夹（自动检索子文件夹），选择保存位置，然后开始转换。")
        root.title(TITLE)
        root.configure(background=BACKGROUND)
        root.geometry("820x710")
        root.minsize(780, 665)
        root.protocol("WM_DELETE_WINDOW", self.close)
        self.styles()
        self.layout()
        self.enable_drop()
        self.root.after(100, self.poll)

    def styles(self):
        style = ttk.Style(self.root)
        style.theme_use("clam")
        font = ("Microsoft YaHei UI", 10)
        self.root.option_add("*Font", font)
        style.configure(".", font=font, background=BACKGROUND, foreground=TEXT)
        style.configure("Muted.TLabel", foreground=MUTED)
        style.configure("Title.TLabel", font=("Microsoft YaHei UI", 24, "bold"))
        style.configure("TButton", background="#24364b", borderwidth=0, padding=(12, 8))
        style.map("TButton", background=[("disabled", PANEL), ("active", "#354d66")],
                  foreground=[("disabled", "#768499"), ("!disabled", TEXT)])
        style.configure("Accent.TButton", background=ACCENT, foreground=BACKGROUND)
        style.map("Accent.TButton", background=[("disabled", PANEL), ("active", "#8fe1c9")],
                  foreground=[("disabled", "#768499"), ("!disabled", BACKGROUND)])
        style.configure("TEntry", fieldbackground=PANEL, foreground=TEXT, insertcolor=TEXT,
                        bordercolor="#2e4157", padding=6)
        style.configure("TCombobox", fieldbackground=PANEL, background=PANEL, arrowcolor=TEXT, padding=5)
        style.map("TCombobox", fieldbackground=[("readonly", PANEL), ("!disabled", PANEL)],
                  foreground=[("readonly", TEXT), ("!disabled", TEXT)])
        style.configure("Treeview", background=PANEL, fieldbackground=PANEL, foreground=TEXT,
                        rowheight=32, borderwidth=0)
        style.configure("Treeview.Heading", font=font, background="#23354a", foreground=TEXT)
        style.map("Treeview", background=[("selected", "#355471")], foreground=[("selected", TEXT)])
        style.configure("Horizontal.TProgressbar", background=ACCENT, troughcolor=PANEL, borderwidth=0)

    def layout(self):
        body = ttk.Frame(self.root, padding=(25, 20))
        body.pack(fill="both", expand=True)
        body.columnconfigure(0, weight=1)
        body.rowconfigure(3, weight=1)

        header = ttk.Frame(body)
        header.grid(row=0, column=0, sticky="ew")
        ttk.Label(header, text="AMOLED 媒体转换", style="Title.TLabel").pack(side="left")
        ttk.Button(header, text="关于", command=self.about).pack(side="right")
        ttk.Label(body, text="微雪 ESP32-S3   /   分辨率与帧率可自定义   /   AVI 与 JPG、PNG",
                  style="Muted.TLabel").grid(row=1, column=0, sticky="w", pady=(4, 16))

        actions = ttk.Frame(body)
        actions.grid(row=2, column=0, sticky="ew", pady=(0, 8))
        self.add_button = ttk.Button(actions, text="＋ 添加视频", command=lambda: self.pick_files(False))
        self.add_button.pack(side="left")
        self.add_images_button = ttk.Button(actions, text="＋ 添加图片", command=lambda: self.pick_files(True))
        self.add_images_button.pack(side="left", padx=(8, 0))
        self.add_folder_button = ttk.Button(actions, text="＋ 添加文件夹", command=self.pick_folder)
        self.add_folder_button.pack(side="left", padx=(8, 0))
        self.remove_button = ttk.Button(actions, text="移除选中", command=self.remove_files)
        self.remove_button.pack(side="left", padx=8)
        self.clear_button = ttk.Button(actions, text="清空", command=self.clear_files)
        self.clear_button.pack(side="left")
        self.count_label = ttk.Label(actions, style="Muted.TLabel")
        self.count_label.pack(side="right")

        listing = ttk.Frame(body)
        listing.grid(row=3, column=0, sticky="nsew")
        listing.columnconfigure(0, weight=1)
        listing.rowconfigure(0, weight=1)
        self.listing = listing
        self.tree = ttk.Treeview(listing, columns=("name", "type", "status"), show="headings", height=5)
        self.tree.heading("name", text="待转换素材（可拖拽到这里）" if self.drag_and_drop else "待转换素材",
                          anchor="w")
        self.tree.heading("type", text="类型", anchor="w")
        self.tree.heading("status", text="状态", anchor="w")
        self.tree.column("name", width=490, minwidth=230)
        self.tree.column("type", width=82, stretch=False)
        self.tree.column("status", width=138, minwidth=105, stretch=False)
        self.tree.grid(row=0, column=0, sticky="nsew")
        scroll = ttk.Scrollbar(listing, orient="vertical", command=self.tree.yview)
        scroll.grid(row=0, column=1, sticky="ns")
        self.tree.configure(yscrollcommand=scroll.set)
        self.tree.bind("<Delete>", lambda event: self.remove_files())

        destination = ttk.Frame(body)
        destination.grid(row=4, column=0, sticky="ew", pady=(14, 8))
        destination.columnconfigure(1, weight=1)
        ttk.Label(destination, text="保存到").grid(row=0, column=0, padx=(0, 10))
        self.directory_entry = ttk.Entry(destination, textvariable=self.directory)
        self.directory_entry.grid(row=0, column=1, sticky="ew")
        self.directory_button = ttk.Button(destination, text="选择…", command=self.pick_directory)
        self.directory_button.grid(row=0, column=2, padx=(8, 0))
        self.folder_button = ttk.Button(destination, text="打开文件夹", command=self.open_folder)
        self.folder_button.grid(row=0, column=3, padx=(8, 0))

        options = ttk.Frame(body)
        options.grid(row=5, column=0, sticky="ew", pady=(0, 12))
        options.columnconfigure(1, weight=1)
        options.columnconfigure(3, weight=1)
        ttk.Label(options, text="分辨率").grid(row=0, column=0, sticky="w", padx=(0, 8), pady=(0, 6))
        self.resolution_box = ttk.Combobox(options, textvariable=self.resolution, values=RESOLUTIONS,
                                           width=17)
        self.resolution_box.grid(row=0, column=1, sticky="ew", pady=(0, 6))
        ttk.Label(options, text="帧率").grid(row=0, column=2, sticky="w", padx=(18, 8), pady=(0, 6))
        self.frame_rate_box = ttk.Combobox(options, textvariable=self.frame_rate, values=FRAME_RATES,
                                           width=22)
        self.frame_rate_box.grid(row=0, column=3, sticky="ew", pady=(0, 6))
        ttk.Label(options, text="视频画质").grid(row=1, column=0, sticky="w", padx=(0, 8), pady=(0, 6))
        self.quality_box = ttk.Combobox(options, textvariable=self.quality, values=tuple(QUALITY),
                                        state="readonly", width=17)
        self.quality_box.grid(row=1, column=1, sticky="ew", pady=(0, 6))
        ttk.Label(options, text="转换范围").grid(row=1, column=2, sticky="w", padx=(18, 8), pady=(0, 6))
        self.duration_box = ttk.Combobox(options, textvariable=self.duration, values=tuple(DURATION),
                                         state="readonly", width=22)
        self.duration_box.grid(row=1, column=3, sticky="ew", pady=(0, 6))
        ttk.Label(options, text="图片格式").grid(row=2, column=0, sticky="w", padx=(0, 8))
        self.image_format_box = ttk.Combobox(options, textvariable=self.image_format,
                                             values=tuple(IMAGE_FORMAT), state="readonly", width=17)
        self.image_format_box.grid(row=2, column=1, sticky="ew")
        ttk.Label(options, text="图片构图").grid(row=2, column=2, sticky="w", padx=(18, 8))
        self.image_fit_box = ttk.Combobox(options, textvariable=self.image_fit, values=tuple(IMAGE_FIT),
                                          state="readonly", width=22)
        self.image_fit_box.grid(row=2, column=3, sticky="ew")

        ttk.Label(body,
                  text="分辨率可直接输入，如 480 × 480 或 640x480；帧率同样可直接输入。"
                       "开发板可播放不超过 480 × 480、30 帧/秒的 AVI，超出后需要其他设备播放。"
                       "视频保留音轨，单文件上限 2 GB。PNG 保留透明度，JPG 以黑色填底。",
                  style="Muted.TLabel", wraplength=740).grid(
            row=6, column=0, sticky="w", pady=(0, 10))

        self.progress = ttk.Progressbar(body, mode="determinate")
        self.progress.grid(row=7, column=0, sticky="ew", pady=(0, 10))
        ttk.Label(body, textvariable=self.status, wraplength=740).grid(row=8, column=0, sticky="w")
        footer = ttk.Frame(body)
        footer.grid(row=9, column=0, sticky="ew", pady=(14, 0))
        self.error_button = ttk.Button(footer, text="查看错误", command=self.show_errors, state="disabled")
        self.error_button.pack(side="left")
        self.start_button = ttk.Button(footer, text="开始转换", style="Accent.TButton", command=self.start)
        self.start_button.pack(side="right")
        self.cancel_button = ttk.Button(footer, text="取消转换", command=self.request_cancel, state="disabled")
        self.cancel_button.pack(side="right", padx=(0, 8))
        self.update_count()

    def enable_drop(self):
        if not self.drag_and_drop:
            return
        for widget in (self.root, self.listing, self.tree):
            try:
                widget.drop_target_register(DND_FILES)
                widget.dnd_bind("<<Drop>>", self.drop_files)
            except tk.TclError:
                pass

    def drop_files(self, event):
        if self.running:
            return
        try:
            paths = self.root.tk.splitlist(event.data)
        except tk.TclError:
            paths = (event.data,)
        self.add_paths(paths)

    def update_count(self):
        images = sum(path.suffix.lower() in IMAGE_SUFFIXES for path in self.files.values())
        self.count_label.configure(text=f"{len(self.files) - images} 个视频 · {images} 张图片")
        self.start_button.configure(state="normal" if self.files and not self.running else "disabled")

    def add_paths(self, paths):
        """Add files; a directory is walked recursively for supported media."""
        known = set(self.files.values())
        added = skipped = 0
        for raw in paths:
            path = Path(raw).resolve()
            if path.is_dir():
                found = 0
                try:
                    for child in sorted(path.rglob("*")):
                        if child.is_file() and child.suffix.lower() in SOURCE_SUFFIXES:
                            found += 1
                            if child in known:
                                continue
                            kind = "图片" if child.suffix.lower() in IMAGE_SUFFIXES else "视频"
                            item = self.tree.insert("", "end",
                                                    values=(str(child.relative_to(path)), kind, "等待转换"))
                            self.files[item] = child
                            known.add(child)
                            added += 1
                except OSError as error:
                    self.errors.append(f"读取文件夹失败：{path}\n{error}")
                    self.error_button.configure(state="normal")
                if found == 0:
                    skipped += 1
            elif path.is_file() and path.suffix.lower() in SOURCE_SUFFIXES and path not in known:
                kind = "图片" if path.suffix.lower() in IMAGE_SUFFIXES else "视频"
                item = self.tree.insert("", "end", values=(path.name, kind, "等待转换"))
                self.files[item] = path
                known.add(path)
                added += 1
            else:
                skipped += 1
        self.update_count()
        if added and skipped:
            self.status.set(f"已添加 {added} 个文件，跳过 {skipped} 个不支持的项。")
        elif added:
            self.status.set(f"已添加 {added} 个文件。")
        elif skipped:
            self.status.set("没有找到可转换的视频或图片（支持 "
                            + " ".join(sorted(SOURCE_SUFFIXES)) + "）。")

    def pick_files(self, images):
        kind = "图片" if images else "视频"
        types = IMAGE_TYPES if images else MEDIA_TYPES
        paths = filedialog.askopenfilenames(parent=self.root, title=f"添加{kind}",
                                           filetypes=((f"{kind}文件", types), ("所有文件", "*")))
        self.add_paths(paths)

    def pick_folder(self):
        path = filedialog.askdirectory(parent=self.root, title="添加文件夹（含子文件夹）")
        if path:
            self.add_paths((path,))

    def remove_files(self):
        if self.running:
            return
        for item in self.tree.selection():
            del self.files[item]
            self.tree.delete(item)
        self.update_count()

    def clear_files(self):
        self.tree.delete(*self.tree.get_children())
        self.files.clear()
        self.update_count()

    def pick_directory(self):
        path = filedialog.askdirectory(parent=self.root, title="选择媒体保存位置")
        if path:
            self.directory.set(path)

    def open_folder(self):
        path = Path(self.directory.get()).expanduser()
        if path.is_dir():
            os.startfile(path)
        else:
            messagebox.showinfo(TITLE, "完成转换后可以打开保存文件夹。", parent=self.root)

    def set_running(self, running):
        self.running = running
        state = "disabled" if running else "normal"
        for control in (self.add_button, self.add_images_button, self.add_folder_button,
                        self.remove_button, self.clear_button,
                        self.directory_entry, self.directory_button,
                        self.resolution_box, self.frame_rate_box):
            control.configure(state=state)
        for control in (self.quality_box, self.duration_box, self.image_format_box, self.image_fit_box):
            control.configure(state="disabled" if running else "readonly")
        self.cancel_button.configure(state="normal" if running else "disabled")
        self.update_count()

    def start(self):
        raw_directory = self.directory.get().strip()
        if not raw_directory:
            messagebox.showerror(TITLE, "请选择保存位置。", parent=self.root)
            return
        try:
            width, height = parse_resolution(self.resolution.get())
            fps = parse_fps(self.frame_rate.get())
        except ValueError as error:
            messagebox.showerror(TITLE, str(error), parent=self.root)
            return
        self.resolution.set(f"{width} × {height}")
        self.frame_rate.set(str(fps))
        ffmpeg = ffmpeg_path()
        if any(path.suffix.lower() not in IMAGE_SUFFIXES for path in self.files.values()) and not ffmpeg.is_file():
            messagebox.showerror(TITLE, "转换组件未找到，请重新打开完整的转换器。", parent=self.root)
            return
        output = Path(raw_directory).expanduser().resolve()
        self.errors.clear()
        self.error_button.configure(state="disabled")
        self.cancel.clear()
        self.progress.configure(maximum=len(self.files), value=0)
        for item in self.files:
            self.tree.set(item, "status", "等待转换")
        self.set_running(True)
        threading.Thread(
            target=self.convert_batch, daemon=True,
            args=(ffmpeg, tuple(self.files.items()), output, QUALITY[self.quality.get()],
                  DURATION[self.duration.get()], IMAGE_FORMAT[self.image_format.get()],
                  IMAGE_FIT[self.image_fit.get()], fps, width, height),
        ).start()

    def track_process(self, process):
        with self.process_lock:
            self.process = process
            if process and self.cancel.is_set():
                self.terminate_process()

    def terminate_process(self):
        if self.process and self.process.poll() is None:
            try:
                self.process.terminate()
            except OSError:
                pass

    def request_cancel(self):
        self.cancel.set()
        self.cancel_button.configure(state="disabled")
        self.status.set("正在取消当前任务…")
        with self.process_lock:
            self.terminate_process()

    def convert_batch(self, ffmpeg, files, output, quality, seconds, image_format, crop,
                      fps, width, height):
        complete = failed = 0
        try:
            output.mkdir(parents=True, exist_ok=True)
            for index, (item, source) in enumerate(files, 1):
                if self.cancel.is_set():
                    break
                self.events.put(("state", item, "转换中"))
                self.events.put(("status", f"正在转换 {index}/{len(files)} · {source.name}"))
                try:
                    if source.suffix.lower() in IMAGE_SUFFIXES:
                        result = convert_image(source, output, image_format, crop, self.cancel,
                                               width, height)
                    else:
                        result = convert_file(ffmpeg, source, output, quality, seconds, self.cancel,
                                              lambda elapsed: self.events.put(
                                                  ("status", f"正在转换 {index}/{len(files)} · 已处理 {elapsed}")),
                                              self.track_process, fps, width, height)
                except ConversionCancelled:
                    self.events.put(("state", item, "已取消"))
                    break
                except (OSError, ValueError) as error:
                    failed += 1
                    self.events.put(("error", f"{source.name}\n{error}"))
                    self.events.put(("state", item, "转换失败"))
                else:
                    complete += 1
                    self.events.put(("state", item, f"完成 · {result.suffix[1:].upper()}"))
                self.events.put(("progress", index))
        except OSError as error:
            failed += 1
            self.events.put(("error", f"无法使用保存位置。\n{error}"))
        finally:
            self.events.put(("finish", complete, failed, self.cancel.is_set()))

    def poll(self):
        while True:
            try:
                kind, *data = self.events.get_nowait()
            except queue.Empty:
                break
            if kind == "state":
                self.tree.set(data[0], "status", data[1])
            elif kind == "status" and not self.cancel.is_set():
                self.status.set(data[0])
            elif kind == "progress":
                self.progress.configure(value=data[0])
            elif kind == "error":
                self.errors.append(data[0])
                self.error_button.configure(state="normal")
            elif kind == "finish":
                complete, failed, cancelled = data
                self.set_running(False)
                if self.close_when_done:
                    self.root.destroy()
                    return
                summary = "已取消剩余任务。" if cancelled else "转换结束。"
                self.status.set(f"{summary} 已生成 {complete} 个文件，失败 {failed} 个。")
        self.root.after(100, self.poll)

    def show_errors(self):
        messagebox.showerror(TITLE, "\n\n".join(self.errors[:6]), parent=self.root)

    def about(self):
        dialog = tk.Toplevel(self.root)
        dialog.title(f"关于 {TITLE}")
        dialog.geometry("690x450")
        text = tk.Text(dialog, wrap="word", padx=16, pady=12)
        text.pack(fill="both", expand=True)
        notice = bundled_file("FFmpeg-许可.txt")
        if notice.is_file():
            text.insert("1.0", notice.read_text(encoding="utf-8"))
        else:
            text.insert("1.0", f"{TITLE}\n内置 FFmpeg 9.0.2 由 Gyan 构建，采用 GPLv3 或更高版本。\n"
                        "https://www.gyan.dev/ffmpeg/builds/\nhttps://ffmpeg.org/releases/ffmpeg-9.0.2.tar.xz")
        pillow = bundled_file("Pillow-LICENSE.txt")
        if pillow.is_file():
            text.insert("end", "\n\nPillow · 图片转换组件\n\n" + pillow.read_text(encoding="utf-8"))
        tkdnd = bundled_file("TkDnD-许可.txt")
        if tkdnd.is_file():
            text.insert("end", "\n\nTkinterDnD / TkDND · 拖拽扩展\n\n" + tkdnd.read_text(encoding="utf-8"))
        text.configure(state="disabled")

    def close(self):
        if self.running:
            if messagebox.askyesno(TITLE, "正在转换，是否取消剩余任务并关闭？", parent=self.root):
                self.close_when_done = True
                self.request_cancel()
        else:
            self.root.destroy()


if __name__ == "__main__":
    root, dnd = create_root()
    app = Converter(root, dnd)
    app.add_paths(sys.argv[1:])
    root.mainloop()
