"""Hei Mao Pod 媒体转换工具（Windows Tkinter 图形界面）。

支持三种转换类型：
- 视频：转换为项目视频格式（MJPEG + 可选 WAV + .vix）；
- 音乐封面：240x240 baseline JPEG（≤256 KiB），直接替换原图片；
- 电子书封面：280x400 baseline JPEG（≤512 KiB），直接替换原图片。

只负责交互与进度展示；实际转换在 converter.py 中完成。
依赖用户自行安装的 ffmpeg / ffprobe（不随本工具分发）。
"""

from __future__ import annotations

import os
import queue
import threading
import tkinter as tk
from pathlib import Path
from tkinter import filedialog, messagebox, ttk

import converter
from converter import (
    ConversionCancelled,
    ConversionError,
    ConvertOptions,
    LockAnimationOptions,
    OutputExistsError,
    PictureOptions,
    SUPPORTED_FPS,
)


class ConverterApp:
    PHASE_WEIGHTS = {
        "video": 0.85,
        "audio": 0.10,
        "index": 0.03,
        "finalize": 0.02,
    }
    PHASE_LABELS = {
        "video": "正在转换视频",
        "audio": "正在转换音轨",
        "index": "正在生成索引",
        "finalize": "正在写入输出目录",
        "cover": "正在转换图片",
        "picture": "正在转换图片",
        "lock": "正在转换锁屏动画",
    }
    VIDEO_FILETYPES = [
        ("视频文件", "*.mp4 *.mkv *.mov *.avi *.flv *.webm *.ts *.m4v *.wmv *.mts *.3gp"),
        ("所有文件", "*.*"),
    ]
    IMAGE_FILETYPES = [
        ("图片文件", "*.jpg *.jpeg *.jfif *.png *.bmp *.webp *.tif *.tiff *.gif"),
        ("所有文件", "*.*"),
    ]

    def __init__(self, root: tk.Tk) -> None:
        self.root = root
        self.root.title("Hei Mao Pod 媒体转换工具")
        self.root.minsize(700, 600)
        self.root.geometry("760x700")

        self.mode_var = tk.StringVar(value="video")
        self.input_var = tk.StringVar()
        self.title_var = tk.StringVar()
        self.fps_var = tk.IntVar(value=24)
        self.output_var = tk.StringVar()
        self.preview_var = tk.StringVar()
        self.cover_input_var = tk.StringVar()
        self.cover_info_var = tk.StringVar()
        self.cover_preview_var = tk.StringVar()
        self.picture_input_var = tk.StringVar()
        self.picture_info_var = tk.StringVar()
        self.picture_preview_var = tk.StringVar()
        self.picture_crop_var = tk.StringVar(value="crop")
        self.picture_replace_var = tk.BooleanVar(value=False)
        self.picture_replace_hint_var = tk.StringVar()
        self.picture_output_var = tk.StringVar()
        self.lock_input_var = tk.StringVar()
        self.lock_output_var = tk.StringVar()
        self.lock_info_var = tk.StringVar()
        self.lock_preview_var = tk.StringVar()
        self.status_var = tk.StringVar(value="就绪")
        self.progress_var = tk.DoubleVar(value=0.0)

        self._events: queue.Queue = queue.Queue()
        self._worker: threading.Thread | None = None
        self._cancel_event: threading.Event | None = None
        self._running = False
        self._closing = False
        self._cover_source: Path | None = None
        self._cover_is_folder = False
        self._picture_source: Path | None = None
        self._picture_is_folder = False
        self._lock_source: Path | None = None

        self._build_ui()
        self._bind_variables()
        self._apply_mode()
        self._check_environment()
        self.root.protocol("WM_DELETE_WINDOW", self._on_close)
        self.root.after(100, self._poll_events)

    # ------------------------------------------------------------------ UI
    def _build_ui(self) -> None:
        main = ttk.Frame(self.root, padding=12)
        main.grid(row=0, column=0, sticky="nsew")
        self.root.rowconfigure(0, weight=1)
        self.root.columnconfigure(0, weight=1)
        main.columnconfigure(0, weight=1)

        # 转换类型
        mode_frame = ttk.LabelFrame(main, text="转换类型")
        mode_frame.grid(row=0, column=0, sticky="ew", pady=(0, 8))
        self.mode_buttons: list[ttk.Radiobutton] = []
        for index, (mode, text) in enumerate(
            (
                ("video", "视频转换"),
                ("music", "音乐封面"),
                ("ebook", "电子书封面"),
                ("picture", "普通图片"),
                ("lock", "锁屏动画"),
            )
        ):
            rb = ttk.Radiobutton(
                mode_frame, text=text, value=mode, variable=self.mode_var
            )
            rb.grid(row=0, column=index, padx=(8, 18), pady=6, sticky="w")
            self.mode_buttons.append(rb)

        # 内容区域：视频 / 封面
        content = ttk.Frame(main)
        content.grid(row=1, column=0, sticky="ew")
        content.columnconfigure(0, weight=1)

        self.video_frame = ttk.Frame(content)
        self.cover_frame = ttk.Frame(content)
        self.picture_frame = ttk.Frame(content)
        self.lock_frame = ttk.Frame(content)
        self.video_frame.grid(row=0, column=0, sticky="ew")
        self.cover_frame.grid(row=0, column=0, sticky="ew")
        self.picture_frame.grid(row=0, column=0, sticky="ew")
        self.lock_frame.grid(row=0, column=0, sticky="ew")
        self.cover_frame.grid_remove()
        self.picture_frame.grid_remove()
        self.lock_frame.grid_remove()

        self._build_video_frame()
        self._build_cover_frame()
        self._build_picture_frame()
        self._build_lock_frame()

        # 进度条和状态
        self.progress = ttk.Progressbar(
            main,
            mode="determinate",
            maximum=100.0,
            variable=self.progress_var,
        )
        self.progress.grid(row=2, column=0, sticky="ew", pady=(8, 2))
        ttk.Label(main, textvariable=self.status_var).grid(
            row=3, column=0, sticky="w", pady=(0, 4)
        )

        # 日志
        log_frame = ttk.LabelFrame(main, text="日志")
        log_frame.grid(row=4, column=0, sticky="nsew", pady=(4, 4))
        main.rowconfigure(4, weight=1)
        log_frame.rowconfigure(0, weight=1)
        log_frame.columnconfigure(0, weight=1)
        self.log_text = tk.Text(log_frame, height=9, wrap="word", state="disabled")
        self.log_text.grid(row=0, column=0, sticky="nsew", padx=(4, 0), pady=4)
        scrollbar = ttk.Scrollbar(log_frame, orient="vertical", command=self.log_text.yview)
        scrollbar.grid(row=0, column=1, sticky="ns", pady=4)
        self.log_text.configure(yscrollcommand=scrollbar.set)

        # 操作按钮
        buttons = ttk.Frame(main)
        buttons.grid(row=5, column=0, sticky="e", pady=(4, 0))
        self.convert_btn = ttk.Button(buttons, text="开始转换", command=self._start)
        self.convert_btn.grid(row=0, column=0, padx=(0, 8))
        self.cancel_btn = ttk.Button(
            buttons, text="取消", command=self._cancel, state="disabled"
        )
        self.cancel_btn.grid(row=0, column=1)

    def _build_video_frame(self) -> None:
        frame = self.video_frame
        frame.columnconfigure(1, weight=1)

        ttk.Label(frame, text="输入视频：").grid(row=0, column=0, sticky="w", pady=4)
        self.input_entry = ttk.Entry(frame, textvariable=self.input_var)
        self.input_entry.grid(row=0, column=1, sticky="ew", padx=(6, 6), pady=4)
        self.input_btn = ttk.Button(frame, text="选择视频...", command=self._browse_input)
        self.input_btn.grid(row=0, column=2, sticky="ew", pady=4)

        ttk.Label(frame, text="输出标题：").grid(row=1, column=0, sticky="w", pady=4)
        self.title_entry = ttk.Entry(frame, textvariable=self.title_var)
        self.title_entry.grid(row=1, column=1, sticky="ew", padx=(6, 6), pady=4)
        ttk.Label(frame, text="可编辑", foreground="#666666").grid(
            row=1, column=2, sticky="w", pady=4
        )

        ttk.Label(frame, text="输出帧率：").grid(row=2, column=0, sticky="w", pady=4)
        fps_frame = ttk.Frame(frame)
        fps_frame.grid(row=2, column=1, columnspan=2, sticky="w", padx=(6, 0), pady=4)
        self.fps_buttons: list[ttk.Radiobutton] = []
        for index, (fps, label) in enumerate(
            ((24, "24fps（推荐）"), (30, "30fps"), (60, "60fps"))
        ):
            rb = ttk.Radiobutton(
                fps_frame, text=label, value=fps, variable=self.fps_var
            )
            rb.grid(row=0, column=index, padx=(0, 18))
            self.fps_buttons.append(rb)
        ttk.Label(fps_frame, text="24fps 文件更小，设备压力更低", foreground="#666666").grid(
            row=0, column=3, padx=(4, 0)
        )

        ttk.Label(frame, text="输出目录：").grid(row=3, column=0, sticky="w", pady=4)
        self.output_entry = ttk.Entry(frame, textvariable=self.output_var)
        self.output_entry.grid(row=3, column=1, sticky="ew", padx=(6, 6), pady=4)
        self.output_btn = ttk.Button(frame, text="选择目录...", command=self._browse_output)
        self.output_btn.grid(row=3, column=2, sticky="ew", pady=4)

        preview_frame = ttk.LabelFrame(frame, text="输出结构")
        preview_frame.grid(row=4, column=0, columnspan=3, sticky="ew", pady=(8, 4))
        preview_frame.columnconfigure(0, weight=1)
        ttk.Label(
            preview_frame,
            textvariable=self.preview_var,
            justify="left",
            wraplength=650,
            padding=6,
        ).grid(row=0, column=0, sticky="w")

    def _build_cover_frame(self) -> None:
        frame = self.cover_frame
        frame.columnconfigure(1, weight=1)

        ttk.Label(frame, text="目标规格：").grid(row=0, column=0, sticky="nw", pady=(4, 2))
        ttk.Label(
            frame,
            textvariable=self.cover_info_var,
            justify="left",
            wraplength=640,
        ).grid(row=0, column=1, columnspan=2, sticky="w", padx=(6, 0), pady=(4, 2))

        ttk.Label(frame, text="图片/文件夹：").grid(row=1, column=0, sticky="w", pady=4)
        self.cover_entry = ttk.Entry(
            frame, textvariable=self.cover_input_var, state="readonly"
        )
        self.cover_entry.grid(row=1, column=1, sticky="ew", padx=(6, 6), pady=4)
        self.cover_file_btn = ttk.Button(
            frame, text="选择单张图片...", command=self._browse_cover_file
        )
        self.cover_file_btn.grid(row=1, column=2, sticky="ew", pady=4)
        self.cover_folder_btn = ttk.Button(
            frame, text="选择文件夹（批量）...", command=self._browse_cover_folder
        )
        self.cover_folder_btn.grid(row=2, column=2, sticky="ew", pady=(0, 4))

        preview_frame = ttk.LabelFrame(frame, text="处理规则")
        preview_frame.grid(row=3, column=0, columnspan=3, sticky="ew", pady=(8, 4))
        preview_frame.columnconfigure(0, weight=1)
        ttk.Label(
            preview_frame,
            textvariable=self.cover_preview_var,
            justify="left",
            wraplength=650,
            padding=6,
        ).grid(row=0, column=0, sticky="w")

    def _build_picture_frame(self) -> None:
        frame = self.picture_frame
        frame.columnconfigure(1, weight=1)

        ttk.Label(frame, text="目标规格：").grid(row=0, column=0, sticky="nw", pady=(4, 2))
        ttk.Label(
            frame,
            textvariable=self.picture_info_var,
            justify="left",
            wraplength=640,
        ).grid(row=0, column=1, columnspan=2, sticky="w", padx=(6, 0), pady=(4, 2))

        ttk.Label(frame, text="图片/文件夹：").grid(row=1, column=0, sticky="w", pady=4)
        self.picture_entry = ttk.Entry(
            frame, textvariable=self.picture_input_var, state="readonly"
        )
        self.picture_entry.grid(row=1, column=1, columnspan=2, sticky="ew", padx=(6, 0), pady=4)

        select_row = ttk.Frame(frame)
        select_row.grid(row=2, column=1, columnspan=2, sticky="w", padx=(6, 0), pady=(0, 4))
        self.picture_file_btn = ttk.Button(
            select_row, text="选择单张图片...", command=self._browse_picture_file
        )
        self.picture_file_btn.grid(row=0, column=0, padx=(0, 8))
        self.picture_folder_btn = ttk.Button(
            select_row, text="选择文件夹（批量）...", command=self._browse_picture_folder
        )
        self.picture_folder_btn.grid(row=0, column=1)

        ttk.Label(frame, text="缩放方式：").grid(row=3, column=0, sticky="w", pady=4)
        crop_frame = ttk.Frame(frame)
        crop_frame.grid(row=3, column=1, columnspan=2, sticky="w", padx=(6, 0), pady=4)
        self.picture_crop_buttons: list[ttk.Radiobutton] = []
        for index, (value, text) in enumerate(
            (
                ("crop", "居中裁剪填满（默认）"),
                ("fit", "完整显示（补黑边）"),
            )
        ):
            rb = ttk.Radiobutton(
                crop_frame, text=text, value=value, variable=self.picture_crop_var
            )
            rb.grid(row=0, column=index, padx=(0, 18))
            self.picture_crop_buttons.append(rb)

        ttk.Label(frame, text="输出方式：").grid(row=4, column=0, sticky="w", pady=4)
        self.picture_replace_check = ttk.Checkbutton(
            frame,
            text="直接替换原图片（覆盖原图）",
            variable=self.picture_replace_var,
        )
        self.picture_replace_check.grid(row=4, column=1, columnspan=2, sticky="w", padx=(6, 0), pady=4)
        ttk.Label(
            frame,
            textvariable=self.picture_replace_hint_var,
            justify="left",
            wraplength=620,
            foreground="#666666",
        ).grid(row=5, column=1, columnspan=2, sticky="w", padx=(6, 0), pady=(0, 4))

        ttk.Label(frame, text="输出目录：").grid(row=6, column=0, sticky="w", pady=4)
        self.picture_output_entry = ttk.Entry(
            frame, textvariable=self.picture_output_var, state="readonly"
        )
        self.picture_output_entry.grid(row=6, column=1, sticky="ew", padx=(6, 6), pady=4)
        self.picture_output_btn = ttk.Button(
            frame, text="选择目录...", command=self._browse_picture_output
        )
        self.picture_output_btn.grid(row=6, column=2, sticky="ew", pady=4)

        preview_frame = ttk.LabelFrame(frame, text="处理规则与输出预览")
        preview_frame.grid(row=7, column=0, columnspan=3, sticky="ew", pady=(8, 4))
        preview_frame.columnconfigure(0, weight=1)
        ttk.Label(
            preview_frame,
            textvariable=self.picture_preview_var,
            justify="left",
            wraplength=650,
            padding=6,
        ).grid(row=0, column=0, sticky="w")

    def _build_lock_frame(self) -> None:
        frame = self.lock_frame
        frame.columnconfigure(1, weight=1)

        ttk.Label(frame, text="目标规格：").grid(row=0, column=0, sticky="nw", pady=(4, 2))
        ttk.Label(
            frame,
            textvariable=self.lock_info_var,
            justify="left",
            wraplength=640,
        ).grid(row=0, column=1, columnspan=2, sticky="w", padx=(6, 0), pady=(4, 2))

        ttk.Label(frame, text="输入视频：").grid(row=1, column=0, sticky="w", pady=4)
        self.lock_input_entry = ttk.Entry(
            frame, textvariable=self.lock_input_var, state="readonly"
        )
        self.lock_input_entry.grid(row=1, column=1, sticky="ew", padx=(6, 6), pady=4)
        self.lock_input_btn = ttk.Button(
            frame, text="选择视频...", command=self._browse_lock_input
        )
        self.lock_input_btn.grid(row=1, column=2, sticky="ew", pady=4)

        ttk.Label(frame, text="输出目录：").grid(row=2, column=0, sticky="w", pady=4)
        self.lock_output_entry = ttk.Entry(
            frame, textvariable=self.lock_output_var, state="readonly"
        )
        self.lock_output_entry.grid(row=2, column=1, sticky="ew", padx=(6, 6), pady=4)
        self.lock_output_btn = ttk.Button(
            frame, text="选择目录...", command=self._browse_lock_output
        )
        self.lock_output_btn.grid(row=2, column=2, sticky="ew", pady=4)

        preview_frame = ttk.LabelFrame(frame, text="处理规则与输出预览")
        preview_frame.grid(row=3, column=0, columnspan=3, sticky="ew", pady=(8, 4))
        preview_frame.columnconfigure(0, weight=1)
        ttk.Label(
            preview_frame,
            textvariable=self.lock_preview_var,
            justify="left",
            wraplength=650,
            padding=6,
        ).grid(row=0, column=0, sticky="w")

    def _bind_variables(self) -> None:
        self.title_var.trace_add("write", self._on_form_change)
        self.fps_var.trace_add("write", self._on_form_change)
        self.output_var.trace_add("write", self._on_form_change)
        self.cover_input_var.trace_add("write", self._on_form_change)
        self.picture_input_var.trace_add("write", self._on_form_change)
        self.picture_crop_var.trace_add("write", self._on_form_change)
        self.picture_output_var.trace_add("write", self._on_form_change)
        self.picture_replace_var.trace_add("write", self._on_picture_replace_change)
        self.lock_input_var.trace_add("write", self._on_form_change)
        self.lock_output_var.trace_add("write", self._on_form_change)
        self.mode_var.trace_add("write", self._on_mode_change)

    def _on_form_change(self, *_args) -> None:
        self._update_preview()

    def _on_mode_change(self, *_args) -> None:
        if self._running:
            return
        self._apply_mode()

    def _on_picture_replace_change(self, *_args) -> None:
        if self._running:
            return
        self._update_picture_replace_state()
        self._update_preview()

    def _update_picture_replace_state(self) -> None:
        replace = bool(self.picture_replace_var.get())
        if replace:
            self.picture_replace_hint_var.set(
                "已开启：直接替换原图片——.jpg 原位置覆盖；其他格式转为同名 .jpg 后删除原文件；"
                "如果同名 .jpg 已存在则跳过。原图会被覆盖，建议提前备份。"
            )
        else:
            self.picture_replace_hint_var.set(
                "未开启：保留原图，所有转换结果平铺输出到下方选择的目录；"
                "同名文件自动追加 _1、_2 等后缀，不会覆盖已有文件。"
            )
        if self._running:
            state = "disabled"
        else:
            state = "disabled" if replace else "readonly"
        self.picture_output_entry.configure(state=state)
        self.picture_output_btn.configure(
            state="disabled" if (self._running or replace) else "normal"
        )

    def _apply_mode(self) -> None:
        mode = self.mode_var.get()
        for frame in (self.video_frame, self.cover_frame, self.picture_frame, self.lock_frame):
            frame.grid_remove()
        if mode == "video":
            self.video_frame.grid()
        elif mode == "picture":
            self.picture_frame.grid()
            self._update_picture_replace_state()
        elif mode == "lock":
            self.lock_frame.grid()
        else:
            self.cover_frame.grid()
        self.status_var.set("就绪")
        self.progress_var.set(0.0)
        self._update_preview()

    def _update_preview(self) -> None:
        mode = self.mode_var.get()
        if mode == "video":
            if not converter.sanitize_title(self.title_var.get()):
                self.preview_var.set("选择输入视频后会自动填入输出标题")
                return
            try:
                stem, files = converter.preview_output_names(
                    self.title_var.get(), int(self.fps_var.get())
                )
            except (ConversionError, ValueError, tk.TclError):
                self.preview_var.set("请填写有效的输出标题（不能为空）")
                return
            output_root = self.output_var.get().strip()
            lines = [stem + os.sep] + ["  " + name for name in files]
            if output_root:
                lines[0] = str(Path(output_root) / stem) + os.sep
            else:
                lines[0] = stem + os.sep + "    （请选择输出目录）"
            lines.append("  .wav 仅当源视频包含音轨时生成")
            self.preview_var.set("\n".join(lines))
            return

        if mode == "picture":
            self.picture_info_var.set(
                "普通图片：460×460 baseline JPEG，最大 2 MiB。\n"
                "支持居中裁剪填满（默认）或完整显示补黑边；可选择保留原图输出到目录或直接替换原图。"
            )
            lines: list[str] = []
            source = self._picture_source
            if not source:
                lines.append("请选择单张图片，或选择文件夹批量处理（递归所有子文件夹）：")
                lines.append("  - 单张图片：只转换该图片；")
                lines.append("  - 文件夹：递归转换其中全部支持图片并平铺输出。")
            elif self._picture_is_folder:
                lines.append("输入文件夹（递归所有子文件夹）：{}".format(source))
            else:
                lines.append("输入单张图片：{}".format(source))
            if self.picture_crop_var.get() == "crop":
                lines.append(
                    "缩放方式：居中裁剪填满——按短边裁出居中正方形后缩放到 460×460，画面边缘会被裁掉。"
                )
            else:
                lines.append(
                    "缩放方式：完整显示——等比缩放到 460×460 内，空白处补黑边，不裁掉画面。"
                )
            if self.picture_replace_var.get():
                lines.append(
                    "输出方式：直接替换原图片（.jpg 原位覆盖；其他格式转为同名 .jpg 后删除原文件；"
                    "同名 .jpg 已存在则跳过）。"
                )
            else:
                output_root = self.picture_output_var.get().strip()
                if output_root:
                    lines.append(
                        "输出方式：保留原图，全部结果平铺输出到：{}（同名自动追加 _1、_2）。".format(
                            output_root
                        )
                    )
                else:
                    lines.append("输出方式：保留原图，平铺输出到指定目录（请选择输出目录）。")
            lines.append(
                "支持扩展名：{}。".format(" / ".join(sorted(converter.IMAGE_EXTENSIONS)))
            )
            self.picture_preview_var.set("\n".join(lines))
            return

        if mode == "lock":
            self.lock_info_var.set(
                "锁屏动画：{}×{} baseline JPEG 帧流，固定 60fps，时长 ≤{:.0f} 秒，文件 ≤4 MiB。\n"
                "仅居中裁剪填满；初始质量 q:v {}；超过 4 MiB 时自动降低质量重试，"
                "并在完成后弹窗提示；仅单文件转换，忽略音频，不生成 WAV/.vix。".format(
                    converter.LOCK_ANIMATION_WIDTH,
                    converter.LOCK_ANIMATION_HEIGHT,
                    converter.LOCK_ANIMATION_MAX_SECONDS,
                    converter.LOCK_ANIMATION_QUALITY,
                )
            )
            lines: list[str] = []
            if self._lock_source:
                lines.append("输入视频：{}".format(self._lock_source))
            else:
                lines.append("输入视频：请选择（支持 FFmpeg 可解码的任意视频格式）")
            output_text = self.lock_output_var.get().strip()
            if output_text:
                lines.append(
                    "输出文件：{}".format(
                        Path(output_text) / converter.LOCK_ANIMATION_FILENAME
                    )
                )
            else:
                lines.append("输出文件：请选择输出目录，将在该目录下直接写入 000.mjpeg")
            lines.append(
                "说明：视频时长超过 {:.0f} 秒会在转换前直接报错；初始质量 q:v {}，"
                "生成文件超过 4 MiB 会自动降低质量重试，并在完成后弹窗提示；"
                "最低质量仍超限时直接报错。".format(
                    converter.LOCK_ANIMATION_MAX_SECONDS,
                    converter.LOCK_ANIMATION_QUALITY,
                )
            )
            lines.append(
                "帧率说明：输出按 60fps 生成（如 3 秒 = 180 帧）；原始 MJPEG 没有帧率元数据，"
                "电脑播放器可能按 30fps 显示成 2 倍时长，设备固定按 60fps 播放。"
            )
            lines.append(
                "使用：将 000.mjpeg 放到 SD 卡 HEI_MAO_POD_SYS/MEDIA/lock_scr/000.mjpeg 后重启设备生效。"
            )
            self.lock_preview_var.set("\n".join(lines))
            return

        spec = converter.get_cover_spec(mode)
        if mode == "music":
            self.cover_info_var.set(
                "音乐封面：{}×{} baseline JPEG，最大 {} KiB（与音频同主名的 .jpg）。\n"
                "转换后直接替换原图片；原始图片会被覆盖，建议提前备份。".format(
                    spec.width, spec.height, spec.max_bytes // 1024
                )
            )
        else:
            self.cover_info_var.set(
                "电子书封面：{}×{} baseline JPEG，最大 {} KiB（项目推荐规格，显示比例 140×200）。\n"
                "转换后直接替换原图片；原始图片会被覆盖，建议提前备份。".format(
                    spec.width, spec.height, spec.max_bytes // 1024
                )
            )
        if not self._cover_source:
            self.cover_preview_var.set(
                "请选择单张图片，或选择文件夹批量处理：\n"
                "- 选择单张图片：只转换该图片；\n"
                "- 选择文件夹：递归转换该文件夹及所有子文件夹中的全部支持图片。\n"
                "支持扩展名：{}。".format(
                    " / ".join(sorted(converter.IMAGE_EXTENSIONS))
                )
            )
            return
        source = self._cover_source
        if self._cover_is_folder:
            kind_text = "文件夹（递归包含所有子文件夹）"
            scope_text = "转换该文件夹内所有支持的图片"
        else:
            kind_text = "单张图片"
            scope_text = "只转换所选图片"
        self.cover_preview_var.set(
            "{}：{}\n{}\n"
            "替换规则：.jpg 原位置覆盖；其他图片格式转换为同主名的 .jpg 后删除原文件；\n"
            "如果同主名 .jpg 已存在则会跳过该文件，避免误覆盖已有图片。".format(
                kind_text, source, scope_text
            )
        )

    def _append_log(self, message: str) -> None:
        def do_append() -> None:
            self.log_text.configure(state="normal")
            self.log_text.insert("end", message + "\n")
            self.log_text.see("end")
            self.log_text.configure(state="disabled")

        do_append()

    def _check_environment(self) -> None:
        try:
            ffmpeg, ffprobe = converter.find_ffmpeg_tools()
        except ConversionError as exc:
            self._append_log("警告：" + str(exc))
            self.status_var.set("未检测到 FFmpeg/FFprobe，请先安装并加入 PATH")
            return
        self._append_log("已检测到 FFmpeg：\n  {}\n  {}".format(ffmpeg, ffprobe))
        self._append_log("请选择转换类型和输入文件。")

    # -------------------------------------------------------------- actions
    def _browse_input(self) -> None:
        initial_dir = ""
        if self.output_var.get().strip():
            initial_dir = self.output_var.get().strip()
        elif self.input_var.get().strip():
            initial_dir = str(Path(self.input_var.get().strip()).parent)
        path = filedialog.askopenfilename(
            title="选择输入视频",
            initialdir=initial_dir or None,
            filetypes=self.VIDEO_FILETYPES,
        )
        if not path:
            return
        self.input_var.set(path)
        self.title_var.set(converter.default_title_from_path(Path(path)))
        self._update_preview()

    def _browse_output(self) -> None:
        initial_dir = self.output_var.get().strip()
        if not initial_dir and self.input_var.get().strip():
            initial_dir = str(Path(self.input_var.get().strip()).parent)
        directory = filedialog.askdirectory(
            title="选择输出目录",
            initialdir=initial_dir or None,
            mustexist=True,
        )
        if directory:
            self.output_var.set(directory)
            self._update_preview()

    def _cover_initial_dir(self) -> str:
        if self._cover_source is not None:
            return str(self._cover_source if self._cover_source.is_dir() else self._cover_source.parent)
        if self.input_var.get().strip():
            return str(Path(self.input_var.get().strip()).parent)
        return ""

    def _browse_cover_file(self) -> None:
        path = filedialog.askopenfilename(
            title="选择单张图片",
            initialdir=self._cover_initial_dir() or None,
            filetypes=self.IMAGE_FILETYPES,
        )
        if not path:
            return
        self._cover_source = Path(path)
        self._cover_is_folder = False
        self.cover_input_var.set(path)
        self._update_preview()

    def _browse_cover_folder(self) -> None:
        directory = filedialog.askdirectory(
            title="选择图片文件夹（包含子文件夹）",
            initialdir=self._cover_initial_dir() or None,
            mustexist=True,
        )
        if not directory:
            return
        self._cover_source = Path(directory)
        self._cover_is_folder = True
        self.cover_input_var.set(directory)
        self._update_preview()

    def _picture_initial_dir(self) -> str:
        if self._picture_source is not None:
            return str(self._picture_source if self._picture_source.is_dir() else self._picture_source.parent)
        if self.picture_output_var.get().strip():
            return self.picture_output_var.get().strip()
        return ""

    def _browse_picture_file(self) -> None:
        path = filedialog.askopenfilename(
            title="选择单张图片",
            initialdir=self._picture_initial_dir() or None,
            filetypes=self.IMAGE_FILETYPES,
        )
        if not path:
            return
        self._picture_source = Path(path)
        self._picture_is_folder = False
        self.picture_input_var.set(path)
        self._update_preview()

    def _browse_picture_folder(self) -> None:
        directory = filedialog.askdirectory(
            title="选择图片文件夹（递归所有子文件夹）",
            initialdir=self._picture_initial_dir() or None,
            mustexist=True,
        )
        if not directory:
            return
        self._picture_source = Path(directory)
        self._picture_is_folder = True
        self.picture_input_var.set(directory)
        self._update_preview()

    def _browse_picture_output(self) -> None:
        initial_dir = self.picture_output_var.get().strip() or self._picture_initial_dir()
        directory = filedialog.askdirectory(
            title="选择普通图片输出目录",
            initialdir=initial_dir or None,
            mustexist=True,
        )
        if directory:
            self.picture_output_var.set(directory)
            self._update_preview()

    def _lock_initial_dir(self) -> str:
        if self._lock_source is not None:
            return str(self._lock_source.parent)
        if self.lock_output_var.get().strip():
            return self.lock_output_var.get().strip()
        return ""

    def _browse_lock_input(self) -> None:
        path = filedialog.askopenfilename(
            title="选择锁屏动画源视频",
            initialdir=self._lock_initial_dir() or None,
            filetypes=self.VIDEO_FILETYPES,
        )
        if not path:
            return
        self._lock_source = Path(path)
        self.lock_input_var.set(path)
        self._update_preview()

    def _browse_lock_output(self) -> None:
        initial_dir = self.lock_output_var.get().strip() or self._lock_initial_dir()
        directory = filedialog.askdirectory(
            title="选择锁屏动画输出目录",
            initialdir=initial_dir or None,
            mustexist=True,
        )
        if directory:
            self.lock_output_var.set(directory)
            self._update_preview()

    def _set_running(self, running: bool) -> None:
        self._running = running
        state = "disabled" if running else "normal"
        for rb in self.mode_buttons:
            rb.configure(state=state)
        self.input_entry.configure(state=state)
        self.input_btn.configure(state=state)
        self.output_entry.configure(state=state)
        self.output_btn.configure(state=state)
        self.title_entry.configure(state=state)
        for rb in self.fps_buttons:
            rb.configure(state=state)
        self.cover_entry.configure(state="disabled" if running else "readonly")
        self.cover_file_btn.configure(state=state)
        self.cover_folder_btn.configure(state=state)
        self.picture_entry.configure(state="disabled" if running else "readonly")
        self.picture_file_btn.configure(state=state)
        self.picture_folder_btn.configure(state=state)
        self.picture_replace_check.configure(state=state)
        for rb in self.picture_crop_buttons:
            rb.configure(state=state)
        self._update_picture_replace_state()
        self.lock_input_entry.configure(state="disabled" if running else "readonly")
        self.lock_input_btn.configure(state=state)
        self.lock_output_entry.configure(state="disabled" if running else "readonly")
        self.lock_output_btn.configure(state=state)
        self.convert_btn.configure(state=state)
        self.cancel_btn.configure(state="normal" if running else "disabled")

    def _start(self) -> None:
        if self._running:
            return
        mode = self.mode_var.get()
        if mode == "video":
            self._start_video()
        elif mode == "picture":
            self._start_picture()
        elif mode == "lock":
            self._start_lock()
        else:
            self._start_cover(mode)

    def _start_video(self) -> None:
        input_text = self.input_var.get().strip()
        if not input_text:
            messagebox.showwarning("缺少输入", "请先选择要转换的视频文件。", parent=self.root)
            return
        input_path = Path(input_text)
        if not input_path.is_file():
            messagebox.showwarning("输入无效", "输入视频文件不存在。", parent=self.root)
            return

        raw_title = self.title_var.get()
        clean_title = converter.sanitize_title(raw_title)
        if not clean_title:
            messagebox.showwarning("标题无效", "输出标题不能为空。", parent=self.root)
            return
        if clean_title != raw_title:
            self.title_var.set(clean_title)

        try:
            fps = int(self.fps_var.get())
        except (TypeError, ValueError):
            fps = 0
        if fps not in SUPPORTED_FPS:
            messagebox.showwarning(
                "帧率无效", "请选择 24fps、30fps 或 60fps。", parent=self.root
            )
            return

        output_text = self.output_var.get().strip()
        if not output_text:
            messagebox.showwarning("缺少输出目录", "请先选择输出目录。", parent=self.root)
            return
        output_root = Path(output_text)
        if output_root.exists() and not output_root.is_dir():
            messagebox.showwarning("输出目录无效", "选择的输出路径不是文件夹。", parent=self.root)
            return

        try:
            stem, _ = converter.preview_output_names(clean_title, fps)
        except ConversionError as exc:
            messagebox.showwarning("参数无效", str(exc), parent=self.root)
            return
        final_dir = output_root / stem
        overwrite = False
        if final_dir.exists():
            if not messagebox.askyesno(
                "覆盖确认",
                "输出文件夹已存在：\n{}\n\n是否覆盖？".format(final_dir),
                icon="warning",
                parent=self.root,
            ):
                return
            overwrite = True

        options = ConvertOptions(
            input_path=input_path,
            output_root=output_root,
            title=clean_title,
            fps=fps,
            overwrite=overwrite,
        )
        self._cancel_event = threading.Event()
        self.progress_var.set(0.0)
        self.status_var.set("准备转换...")
        self._append_log("")
        self._append_log("开始转换：{} → {}fps".format(input_path.name, fps))
        self._set_running(True)

        cancel_event = self._cancel_event

        def worker() -> None:
            def progress_cb(phase: str, fraction: float) -> None:
                self._events.put(("progress", phase, fraction))

            def log_cb(message: str) -> None:
                self._events.put(("log", message))

            try:
                result = converter.convert_video(
                    options,
                    progress_cb=progress_cb,
                    cancel_event=cancel_event,
                    log_cb=log_cb,
                )
            except ConversionCancelled:
                self._events.put(("cancelled",))
            except OutputExistsError as exc:
                self._events.put(("error", str(exc)))
            except ConversionError as exc:
                self._events.put(("error", str(exc)))
            except Exception as exc:  # 防止后台线程异常导致界面无响应
                self._events.put(("error", "未预期错误：{}".format(exc)))
            else:
                self._events.put(("done", result))

        self._worker = threading.Thread(target=worker, daemon=True)
        self._worker.start()

    def _start_cover(self, mode: str) -> None:
        source = self._cover_source
        if source is None:
            messagebox.showwarning(
                "缺少输入", "请先选择单张图片，或选择图片文件夹。", parent=self.root
            )
            return
        if self._cover_is_folder:
            if not source.is_dir():
                messagebox.showwarning("输入无效", "所选文件夹不存在。", parent=self.root)
                return
        else:
            if not source.is_file():
                messagebox.showwarning("输入无效", "所选图片文件不存在。", parent=self.root)
                return
            if not converter.is_image_path(source):
                messagebox.showwarning(
                    "格式不支持",
                    "所选文件不是支持的图片格式：{}".format(source.name),
                    parent=self.root,
                )
                return
        is_folder = self._cover_is_folder
        spec = converter.get_cover_spec(mode)
        self._cancel_event = threading.Event()
        self.progress_var.set(0.0)
        self.status_var.set("准备转换图片...")
        self._append_log("")
        self._append_log(
            "开始{}封面转换：{}".format(
                "音乐" if mode == "music" else "电子书",
                source if is_folder else source.name,
            )
        )
        self._set_running(True)
        cancel_event = self._cancel_event

        def worker() -> None:
            def progress_cb(phase: str, fraction: float) -> None:
                self._events.put(("progress", phase, fraction))

            def log_cb(message: str) -> None:
                self._events.put(("log", message))

            try:
                sources = converter.collect_image_files(source) if is_folder else [source]
                if not sources:
                    raise ConversionError("所选文件夹中没有支持的图片文件。")
                log_cb("共找到 {} 张图片".format(len(sources)))
                result = converter.convert_cover_images(
                    sources,
                    spec,
                    progress_cb=progress_cb,
                    cancel_event=cancel_event,
                    log_cb=log_cb,
                )
            except ConversionError as exc:
                self._events.put(("error", str(exc)))
            except Exception as exc:
                self._events.put(("error", "未预期错误：{}".format(exc)))
            else:
                self._events.put(("image_done", result, mode, True))

        self._worker = threading.Thread(target=worker, daemon=True)
        self._worker.start()

    def _start_picture(self) -> None:
        source = self._picture_source
        if source is None:
            messagebox.showwarning(
                "缺少输入", "请先选择单张图片，或选择图片文件夹。", parent=self.root
            )
            return
        if self._picture_is_folder:
            if not source.is_dir():
                messagebox.showwarning("输入无效", "所选文件夹不存在。", parent=self.root)
                return
        else:
            if not source.is_file():
                messagebox.showwarning("输入无效", "所选图片文件不存在。", parent=self.root)
                return
            if not converter.is_image_path(source):
                messagebox.showwarning(
                    "格式不支持",
                    "所选文件不是支持的图片格式：{}".format(source.name),
                    parent=self.root,
                )
                return
        crop_mode = self.picture_crop_var.get()
        if crop_mode not in ("crop", "fit"):
            messagebox.showwarning("缩放方式无效", "请选择居中裁剪填满或完整显示。", parent=self.root)
            return
        direct_replace = bool(self.picture_replace_var.get())
        output_root: Path | None = None
        if not direct_replace:
            output_text = self.picture_output_var.get().strip()
            if not output_text:
                messagebox.showwarning(
                    "缺少输出目录",
                    "未开启“直接替换原图片”时，请先选择输出目录。",
                    parent=self.root,
                )
                return
            output_root = Path(output_text)
            if output_root.exists() and not output_root.is_dir():
                messagebox.showwarning("输出目录无效", "选择的输出路径不是文件夹。", parent=self.root)
                return

        is_folder = self._picture_is_folder
        self._cancel_event = threading.Event()
        self.progress_var.set(0.0)
        self.status_var.set("准备转换图片...")
        crop_text = "居中裁剪填满" if crop_mode == "crop" else "完整显示补黑边"
        dest_text = "直接替换原图片" if direct_replace else "输出目录：{}".format(output_root)
        self._append_log("")
        self._append_log(
            "开始普通图片转换：{}（{}，{}）".format(
                source if is_folder else source.name, crop_text, dest_text
            )
        )
        self._set_running(True)
        cancel_event = self._cancel_event
        options = PictureOptions(
            crop_mode=crop_mode,
            direct_replace=direct_replace,
            output_root=output_root,
        )

        def worker() -> None:
            def progress_cb(phase: str, fraction: float) -> None:
                self._events.put(("progress", phase, fraction))

            def log_cb(message: str) -> None:
                self._events.put(("log", message))

            try:
                sources = converter.collect_image_files(source) if is_folder else [source]
                if not sources:
                    raise ConversionError("所选文件夹中没有支持的图片文件。")
                log_cb("共找到 {} 张图片".format(len(sources)))
                result = converter.convert_picture_images(
                    sources,
                    options,
                    progress_cb=progress_cb,
                    cancel_event=cancel_event,
                    log_cb=log_cb,
                )
            except ConversionError as exc:
                self._events.put(("error", str(exc)))
            except Exception as exc:
                self._events.put(("error", "未预期错误：{}".format(exc)))
            else:
                self._events.put(("image_done", result, "picture", direct_replace))

        self._worker = threading.Thread(target=worker, daemon=True)
        self._worker.start()

    def _start_lock(self) -> None:
        source = self._lock_source
        if source is None or not source.is_file():
            messagebox.showwarning("缺少输入", "请先选择锁屏动画的源视频文件。", parent=self.root)
            return
        output_text = self.lock_output_var.get().strip()
        if not output_text:
            messagebox.showwarning("缺少输出目录", "请先选择输出目录。", parent=self.root)
            return
        output_root = Path(output_text)
        if output_root.exists() and not output_root.is_dir():
            messagebox.showwarning("输出目录无效", "选择的输出路径不是文件夹。", parent=self.root)
            return
        final_path = output_root / converter.LOCK_ANIMATION_FILENAME
        overwrite = False
        if final_path.exists():
            if not messagebox.askyesno(
                "覆盖确认",
                "输出文件已存在：\n{}\n\n是否覆盖？".format(final_path),
                icon="warning",
                parent=self.root,
            ):
                return
            overwrite = True

        options = LockAnimationOptions(
            input_path=source,
            output_root=output_root,
            overwrite=overwrite,
        )
        self._cancel_event = threading.Event()
        self.progress_var.set(0.0)
        self.status_var.set("准备转换锁屏动画...")
        self._append_log("")
        self._append_log(
            "开始锁屏动画转换：{} → {}".format(source.name, final_path)
        )
        self._set_running(True)
        cancel_event = self._cancel_event

        def worker() -> None:
            def progress_cb(phase: str, fraction: float) -> None:
                self._events.put(("progress", phase, fraction))

            def log_cb(message: str) -> None:
                self._events.put(("log", message))

            try:
                result = converter.convert_lock_animation(
                    options,
                    progress_cb=progress_cb,
                    cancel_event=cancel_event,
                    log_cb=log_cb,
                )
            except ConversionCancelled:
                self._events.put(("cancelled",))
            except ConversionError as exc:
                self._events.put(("error", str(exc)))
            except Exception as exc:
                self._events.put(("error", "未预期错误：{}".format(exc)))
            else:
                self._events.put(("lock_done", result))

        self._worker = threading.Thread(target=worker, daemon=True)
        self._worker.start()

    def _cancel(self) -> None:
        if not self._running or self._cancel_event is None:
            return
        self._cancel_event.set()
        self.cancel_btn.configure(state="disabled")
        self.status_var.set("正在取消...")
        self._append_log("正在取消，请稍候...")

    def _on_close(self) -> None:
        if self._running:
            if not messagebox.askyesno(
                "退出",
                "转换仍在进行，确定取消并退出吗？",
                parent=self.root,
            ):
                return
            self._closing = True
            if self._cancel_event is not None:
                self._cancel_event.set()
            self.cancel_btn.configure(state="disabled")
            self.status_var.set("正在取消并退出...")
            return
        self.root.destroy()

    def _poll_events(self) -> None:
        if self._closing and not self._running:
            try:
                self.root.destroy()
            except tk.TclError:
                pass
            return
        try:
            while True:
                event = self._events.get_nowait()
                self._handle_event(event)
        except queue.Empty:
            pass
        except tk.TclError:
            return
        if self.root.winfo_exists():
            self.root.after(100, self._poll_events)

    def _handle_image_done(
        self,
        result: converter.CoverBatchResult,
        mode: str,
        replaced: bool,
    ) -> None:
        self._set_running(False)
        if result.cancelled:
            self.status_var.set("已取消")
        else:
            self.progress_var.set(100.0)
            self.status_var.set("转换完成")
        self._append_log(
            "结果：成功 {}，跳过 {}，失败 {}，共 {}{}".format(
                result.converted,
                result.skipped,
                result.failed,
                result.total,
                "（已取消）" if result.cancelled else "",
            )
        )
        if self._closing:
            return
        if result.cancelled:
            messagebox.showinfo(
                "已取消",
                "转换已取消：成功 {} 张，跳过 {} 张，失败 {} 张。\n"
                "未处理的图片保持不变。".format(
                    result.converted, result.skipped, result.failed
                ),
                parent=self.root,
            )
        elif result.converted > 0:
            extra = ""
            if result.skipped or result.failed:
                extra = "\n跳过 {} 张，失败 {} 张，详情见日志。".format(
                    result.skipped, result.failed
                )
            if replaced:
                body = "已转换并替换 {} 张图片。{}".format(result.converted, extra)
            else:
                body = "已转换并保存 {} 张图片到输出目录。{}".format(result.converted, extra)
            messagebox.showinfo("转换完成", body, parent=self.root)
        elif result.failed > 0:
            messagebox.showerror(
                "转换失败",
                "没有图片转换成功：失败 {} 张，跳过 {} 张。\n详情见日志。".format(
                    result.failed, result.skipped
                ),
                parent=self.root,
            )
        else:
            messagebox.showwarning(
                "未转换",
                "所有 {} 张图片都被跳过，详情见日志。".format(result.skipped),
                parent=self.root,
            )

    def _handle_lock_done(self, result: converter.LockAnimationResult) -> None:
        self._set_running(False)
        self.progress_var.set(100.0)
        self.status_var.set("转换完成")
        self._append_log(
            "完成：{}（{} 帧 / {:.2f} 秒，{} 字节，最终质量 q:v {}）".format(
                result.output_path, result.frames, result.duration, result.size, result.quality
            )
        )
        if result.lowered:
            self._append_log(
                "提示：初始 q:v {} 文件 {} 字节超过 4 MiB，已自动降低质量到 q:v {} 后输出".format(
                    converter.LOCK_ANIMATION_QUALITY, result.initial_size, result.quality
                )
            )
        if self._closing:
            return
        details = (
            "已生成锁屏动画：\n{}\n\n帧数：{}\n循环时长：{:.2f} 秒\n"
            "最终质量：q:v {}\n文件大小：{} 字节（{:.2f} MiB）\n\n"
            "请将 000.mjpeg 复制到 SD 卡：\n"
            "HEI_MAO_POD_SYS\\MEDIA\\lock_scr\\000.mjpeg\n"
            "然后重启设备生效。".format(
                result.output_path,
                result.frames,
                result.duration,
                result.quality,
                result.size,
                result.size / (1024 * 1024),
            )
        )
        if result.lowered:
            messagebox.showwarning(
                "转换完成（已自动降低质量）",
                "初始质量 q:v {} 生成的文件为 {} 字节（{:.2f} MiB），超过 4 MiB 上限。\n"
                "已自动降低质量到 q:v {} 并输出降质量文件。\n\n{}".format(
                    converter.LOCK_ANIMATION_QUALITY,
                    result.initial_size,
                    result.initial_size / (1024 * 1024),
                    result.quality,
                    details,
                ),
                parent=self.root,
            )
        else:
            messagebox.showinfo("转换完成", details, parent=self.root)

    def _handle_event(self, event: tuple) -> None:
        kind = event[0]
        if kind == "log":
            self._append_log(str(event[1]))
        elif kind == "progress":
            _, phase, fraction = event
            fraction = max(0.0, min(1.0, float(fraction)))
            if phase in ("cover", "picture", "lock"):
                self.progress_var.set(fraction * 100.0)
            else:
                base = 0.0
                for name, weight in self.PHASE_WEIGHTS.items():
                    if name == phase:
                        self.progress_var.set((base + fraction * weight) * 100.0)
                        break
                    base += weight
            self.status_var.set(
                "{}... {}%".format(
                    self.PHASE_LABELS.get(phase, "正在处理"),
                    int(self.progress_var.get()),
                )
            )
        elif kind == "done":
            result = event[1]
            self._set_running(False)
            self.progress_var.set(100.0)
            self.status_var.set("转换完成")
            self._append_log("完成：{}".format(result.output_dir))
            if self._closing:
                return
            open_dir = messagebox.askyesno(
                "转换完成",
                "已生成：\n{}\n\n用时 {:.1f} 秒。\n\n是否打开输出目录？".format(
                    result.output_dir, result.elapsed
                ),
                parent=self.root,
            )
            if open_dir:
                try:
                    os.startfile(str(result.output_dir))  # type: ignore[attr-defined]
                except OSError:
                    pass
        elif kind == "image_done":
            self._handle_image_done(event[1], event[2], event[3])
        elif kind == "lock_done":
            self._handle_lock_done(event[1])
        elif kind == "error":
            message = str(event[1])
            self._set_running(False)
            self.status_var.set("转换失败")
            self._append_log("失败：" + message)
            if not self._closing:
                messagebox.showerror("转换失败", message, parent=self.root)
        elif kind == "cancelled":
            self._set_running(False)
            self.status_var.set("已取消")
            self._append_log("已取消，临时文件已清理。")


def main() -> None:
    root = tk.Tk()
    ConverterApp(root)
    root.mainloop()


if __name__ == "__main__":
    main()
