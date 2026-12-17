"""Hei Mao Pod 视频转换核心（无 GUI 依赖）。

将任意 FFmpeg 可解码的视频转换成项目可播放的格式：
  <输出目录>/<标题>_<fps>fps/
      <标题>_<fps>fps.mjpeg   460x460、baseline MJPEG
      <标题>_<fps>fps.wav     48kHz / 16-bit / stereo PCM（源有音轨时）
      <标题>_<fps>fps.vix     HMVX 帧位置索引
"""

from __future__ import annotations

import json
import math
import os
import queue
import re
import shutil
import struct
import subprocess
import sys
import threading
import time
import uuid
from collections import deque
from dataclasses import dataclass
from pathlib import Path
from typing import Callable, Optional

FFMPEG_ENV_DIR = "HEIMAO_POD_FFMPEG_DIR"
SUPPORTED_FPS = (24, 30, 60)
MAX_TITLE_CHARS = 80

OUT_W = 460
OUT_H = 460
AUDIO_RATE = 48000
AUDIO_CHANNELS = 2
VIX_MAGIC = b"HMVX"
VIX_VERSION = 1
VIX_HEADER = struct.Struct("<4sHHIIIII")

# 封面转换：ffmpeg 可解码的常见图片扩展名；批量扫描时只处理这些文件。
IMAGE_EXTENSIONS = frozenset(
    {".jpg", ".jpeg", ".jfif", ".png", ".bmp", ".webp", ".tif", ".tiff", ".gif"}
)
COVER_QUALITIES = (2, 4, 6, 8, 12, 18, 26, 31)

# 锁屏动画：与固件 main/lock_animation.h 保持一致。
LOCK_ANIMATION_FILENAME = "000.mjpeg"
LOCK_ANIMATION_WIDTH = 460
LOCK_ANIMATION_HEIGHT = 460
LOCK_ANIMATION_FPS = 60
LOCK_ANIMATION_MAX_SECONDS = 4.0
LOCK_ANIMATION_MAX_FRAMES = int(LOCK_ANIMATION_FPS * LOCK_ANIMATION_MAX_SECONDS)
LOCK_ANIMATION_MAX_BYTES = 4 * 1024 * 1024
LOCK_ANIMATION_QUALITY = 1
# 初始质量 q:v 1 超过 4 MiB 时，按此顺序自动降低质量（数值越大质量越低）。
LOCK_ANIMATION_QUALITY_LADDER = (1, 2, 3, 4, 6, 8, 10, 12, 16, 20, 24, 31)

_INVALID_FILENAME_CHARS = re.compile(r'[<>:"/\\|?*\x00-\x1f]')
_FPS_SUFFIX_RE = re.compile(r"(?i)_?(?:24|30|60)fps$")

ProgressCallback = Callable[[str, float], None]
LogCallback = Callable[[str], None]


class ConversionError(RuntimeError):
    """转换失败，message 可直接展示给用户。"""


class ConversionCancelled(RuntimeError):
    """用户取消转换。"""


class OutputExistsError(ConversionError):
    """输出文件夹已存在且未允许覆盖。"""


@dataclass
class InputInfo:
    duration: float
    video_index: int
    width: int
    height: int
    audio_index: Optional[int]

    @property
    def has_audio(self) -> bool:
        return self.audio_index is not None


@dataclass
class ConvertOptions:
    input_path: Path
    output_root: Path
    title: str
    fps: int
    overwrite: bool = False


@dataclass
class ConvertResult:
    output_dir: Path
    mjpeg_path: Path
    wav_path: Optional[Path]
    vix_path: Path
    duration: float
    elapsed: float


@dataclass(frozen=True)
class CoverSpec:
    key: str
    label: str
    width: int
    height: int
    max_bytes: int


COVER_SPECS: dict[str, CoverSpec] = {
    # 与固件 cover_loader.h / ebook.c 的限制保持一致。
    "music": CoverSpec("music", "音乐封面", 240, 240, 256 * 1024),
    "ebook": CoverSpec("ebook", "电子书封面", 280, 400, 512 * 1024),
}


@dataclass(frozen=True)
class PictureSpec:
    width: int = 460
    height: int = 460
    max_bytes: int = 2 * 1024 * 1024


PICTURE_SPEC = PictureSpec()


@dataclass
class PictureOptions:
    crop_mode: str = "crop"  # "crop" = 居中裁剪填满；"fit" = 完整显示补黑边
    direct_replace: bool = False
    output_root: Optional[Path] = None


@dataclass
class LockAnimationOptions:
    input_path: Path
    output_root: Path
    overwrite: bool = False


@dataclass
class LockAnimationResult:
    output_path: Path
    size: int
    frames: int
    duration: float
    quality: int
    initial_size: int
    lowered: bool


@dataclass
class CoverItemResult:
    source: Path
    target: Optional[Path]
    status: str  # converted / skipped / failed
    message: str = ""


@dataclass
class CoverBatchResult:
    total: int
    converted: int
    skipped: int
    failed: int
    cancelled: bool
    items: list[CoverItemResult]


def get_cover_spec(cover_type: str | CoverSpec) -> CoverSpec:
    if isinstance(cover_type, CoverSpec):
        return cover_type
    try:
        return COVER_SPECS[cover_type]
    except KeyError as exc:
        raise ConversionError("未知的封面类型：{}".format(cover_type)) from exc


def is_image_path(path: Path) -> bool:
    return path.suffix.lower() in IMAGE_EXTENSIONS


def collect_image_files(folder: Path) -> list[Path]:
    """递归收集文件夹及其所有子文件夹中的支持图片，返回按路径排序的列表。"""
    folder = Path(folder)
    if not folder.is_dir():
        raise ConversionError("文件夹不存在：{}".format(folder))
    files: list[Path] = []
    for root, dirs, names in os.walk(folder):
        dirs.sort(key=str.lower)
        root_path = Path(root)
        for name in sorted(names, key=str.lower):
            candidate = root_path / name
            if is_image_path(candidate) and candidate.is_file():
                files.append(candidate)
    return files


def cover_target_path(source: Path) -> tuple[Path, bool]:
    """返回 (输出路径, 是否原地覆盖)。

    .jpg 原地覆盖（保留文件名大小写）；其他扩展名统一输出同名 .jpg，
    成功后再删除原文件，保证固件能按 .jpg 识别封面。
    """
    source = Path(source)
    if source.suffix.lower() == ".jpg":
        return source, True
    return source.with_suffix(".jpg"), False


def _windows_hidden_flag() -> int:
    return getattr(subprocess, "CREATE_NO_WINDOW", 0) if os.name == "nt" else 0


def _exe_name(name: str) -> str:
    return name + ".exe" if os.name == "nt" else name


def _tool_paths_in_dir(directory: Path) -> tuple[Path, Path]:
    return directory / _exe_name("ffmpeg"), directory / _exe_name("ffprobe")


def find_ffmpeg_tools() -> tuple[Path, Path]:
    """查找 ffmpeg/ffprobe：环境变量目录 → 工具旁边的 bin/ → PATH。"""
    candidate_dirs: list[Path] = []
    env_dir = os.environ.get(FFMPEG_ENV_DIR)
    if env_dir:
        candidate_dirs.append(Path(env_dir))

    bases: list[Path] = []
    if getattr(sys, "frozen", False):
        bases.append(Path(sys.executable).resolve().parent)
        meipass = getattr(sys, "_MEIPASS", None)
        if meipass:
            bases.append(Path(meipass))
    else:
        bases.append(Path(__file__).resolve().parent)
    for base in bases:
        candidate_dirs.append(base / "bin")
        candidate_dirs.append(base)

    for directory in candidate_dirs:
        ffmpeg, ffprobe = _tool_paths_in_dir(directory)
        if ffmpeg.is_file() and ffprobe.is_file():
            return ffmpeg, ffprobe

    ffmpeg_found = shutil.which("ffmpeg")
    ffprobe_found = shutil.which("ffprobe")
    if ffmpeg_found and ffprobe_found:
        return Path(ffmpeg_found), Path(ffprobe_found)

    missing = []
    if not ffmpeg_found:
        missing.append("ffmpeg")
    if not ffprobe_found:
        missing.append("ffprobe")
    raise ConversionError(
        "未找到 {}。请先安装 FFmpeg 并确保 ffmpeg 和 ffprobe 都在系统 PATH 中"
        "（例如在命令行执行 winget install Gyan.FFmpeg），或把 ffmpeg.exe 和 "
        "ffprobe.exe 放到本工具目录的 bin 子目录，或设置环境变量 {}。"
        "安装后请重新启动本工具。".format(" 和 ".join(missing), FFMPEG_ENV_DIR)
    )


def sanitize_title(raw: str) -> str:
    """清理输出标题中的 Windows/FAT32 非法字符和首尾空白。"""
    text = _INVALID_FILENAME_CHARS.sub("_", raw or "")
    text = text.strip(" .")
    if len(text) > MAX_TITLE_CHARS:
        text = text[:MAX_TITLE_CHARS].rstrip(" .")
    return text


def default_title_from_path(input_path: Path) -> str:
    stem = input_path.stem
    stripped = _FPS_SUFFIX_RE.sub("", stem).strip(" .")
    title = sanitize_title(stripped or stem)
    return title or "video"


def output_stem(title: str, fps: int) -> str:
    if fps not in SUPPORTED_FPS:
        raise ConversionError("不支持的帧率：{}（仅支持 24/30/60）".format(fps))
    clean = sanitize_title(title)
    if not clean:
        raise ConversionError("输出标题不能为空")
    return "{}_{}fps".format(clean, fps)


def preview_output_names(title: str, fps: int) -> tuple[str, list[str]]:
    """返回 (文件夹名, 文件列表)，供 GUI 预览输出结构。"""
    stem = output_stem(title, fps)
    return stem, [stem + ".mjpeg", stem + ".wav", stem + ".vix"]


def _decode_tail(lines: deque[str], limit: int = 8) -> str:
    text = "\n".join(list(lines)[-limit:]).strip()
    return text[:1200]


def _run_capture(args: list[str], timeout: float = 60.0) -> subprocess.CompletedProcess:
    try:
        return subprocess.run(
            args,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=timeout,
            creationflags=_windows_hidden_flag(),
        )
    except FileNotFoundError as exc:
        raise ConversionError("无法执行 {}：{}".format(args[0], exc)) from exc
    except subprocess.TimeoutExpired as exc:
        raise ConversionError("调用 {} 超时".format(Path(args[0]).name)) from exc
    except OSError as exc:
        raise ConversionError("无法执行 {}：{}".format(args[0], exc)) from exc


def probe_input(input_path: Path, ffprobe: Path) -> InputInfo:
    proc = _run_capture(
        [
            str(ffprobe),
            "-v", "error",
            "-show_format",
            "-show_streams",
            "-of", "json",
            str(input_path),
        ],
        timeout=30.0,
    )
    if proc.returncode != 0:
        detail = (proc.stderr or "").strip()[-600:]
        raise ConversionError("无法读取输入视频：{}".format(detail or "ffprobe 返回错误"))
    try:
        data = json.loads(proc.stdout or "{}")
    except json.JSONDecodeError as exc:
        raise ConversionError("ffprobe 返回了无法解析的数据") from exc

    streams = data.get("streams") or []
    video_stream = None
    audio_stream = None
    for stream in streams:
        codec_type = stream.get("codec_type")
        if codec_type == "video" and video_stream is None:
            disposition = stream.get("disposition") or {}
            if disposition.get("attached_pic"):
                continue
            video_stream = stream
        elif codec_type == "audio" and audio_stream is None:
            audio_stream = stream
    if video_stream is None:
        raise ConversionError("输入文件不包含可转换的视频画面")

    duration = 0.0
    for source in (data.get("format") or {}, video_stream):
        raw_duration = source.get("duration")
        try:
            value = float(raw_duration)
        except (TypeError, ValueError):
            continue
        if math.isfinite(value) and value > 0:
            duration = value
            break

    def _as_int(value, default=0):
        try:
            return int(value)
        except (TypeError, ValueError):
            return default

    return InputInfo(
        duration=duration,
        video_index=_as_int(video_stream.get("index"), 0),
        width=_as_int(video_stream.get("width")),
        height=_as_int(video_stream.get("height")),
        audio_index=_as_int(audio_stream.get("index")) if audio_stream is not None else None,
    )


_PROGRESS_KEYS = {
    "frame", "fps", "stream_0_0_q", "bitrate", "total_size",
    "out_time_us", "out_time_ms", "out_time", "dup_frames",
    "drop_frames", "speed", "progress",
}


def _run_ffmpeg(
    args: list[str],
    duration: float,
    phase: str,
    progress_cb: Optional[ProgressCallback],
    cancel_event: Optional[threading.Event],
) -> None:
    try:
        proc = subprocess.Popen(
            args,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            encoding="utf-8",
            errors="replace",
            bufsize=1,
            creationflags=_windows_hidden_flag(),
        )
    except FileNotFoundError as exc:
        raise ConversionError("无法启动 FFmpeg：{}".format(exc)) from exc
    except OSError as exc:
        raise ConversionError("无法启动 FFmpeg：{}".format(exc)) from exc

    lines: deque[str] = deque(maxlen=20)
    line_queue: queue.Queue = queue.Queue()

    def reader() -> None:
        try:
            assert proc.stdout is not None
            for line in proc.stdout:
                line_queue.put(line)
        finally:
            line_queue.put(None)

    reader_thread = threading.Thread(target=reader, daemon=True)
    reader_thread.start()

    last_progress = -1.0
    cancelled = False
    try:
        while True:
            if cancel_event is not None and cancel_event.is_set():
                cancelled = True
                try:
                    proc.terminate()
                except OSError:
                    pass
            try:
                line = line_queue.get(timeout=0.1)
            except queue.Empty:
                if proc.poll() is not None and not reader_thread.is_alive():
                    break
                continue
            if line is None:
                break
            line = line.rstrip("\r\n")
            if not line:
                continue
            if line.startswith(("out_time_us=", "out_time_ms=")):
                _, _, raw_value = line.partition("=")
                try:
                    us = int(raw_value)
                except ValueError:
                    continue
                if duration > 0 and us >= 0:
                    fraction = max(0.0, min(1.0, us / 1_000_000.0 / duration))
                    if fraction > last_progress + 0.001:
                        last_progress = fraction
                        if progress_cb:
                            progress_cb(phase, fraction)
                continue
            if line.startswith("progress="):
                if line == "progress=end" and progress_cb and last_progress < 0.999:
                    last_progress = 1.0
                    progress_cb(phase, 1.0)
                continue
            if "=" in line:
                key = line.split("=", 1)[0]
                if key in _PROGRESS_KEYS:
                    continue
            lines.append(line)

        if cancelled:
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
                try:
                    proc.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    pass
        else:
            proc.wait()
    finally:
        if proc.poll() is None:
            try:
                proc.kill()
            except OSError:
                pass
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                pass
        reader_thread.join(timeout=1.0)
        if proc.stdout is not None:
            try:
                proc.stdout.close()
            except OSError:
                pass

    if cancelled:
        raise ConversionCancelled("已取消")
    if proc.returncode != 0:
        detail = _decode_tail(lines)
        raise ConversionError(
            "FFmpeg {}失败{}".format(
                "转换" if phase in ("video", "lock") else "处理音轨",
                "：\n" + detail if detail else "（返回码 {}）".format(proc.returncode),
            )
        )


def _build_vix(
    ffprobe: Path,
    mjpeg_path: Path,
    fps: int,
    vix_path: Path,
    cancel_event: Optional[threading.Event],
) -> tuple[int, int]:
    """校验 MJPEG 并生成与项目 scripts/mjpeg_index.py 一致的 .vix。"""
    if cancel_event is not None and cancel_event.is_set():
        raise ConversionCancelled("已取消")
    proc = _run_capture(
        [
            str(ffprobe),
            "-v", "error",
            "-f", "mjpeg",
            "-framerate", str(fps),
            "-show_entries", "stream=codec_name,width,height:packet=pos",
            "-of", "json",
            str(mjpeg_path),
        ],
        timeout=120.0,
    )
    if proc.returncode != 0:
        detail = (proc.stderr or "").strip()[-600:]
        raise ConversionError("无法分析生成的 MJPEG：{}".format(detail or "ffprobe 返回错误"))
    try:
        data = json.loads(proc.stdout or "{}")
    except json.JSONDecodeError as exc:
        raise ConversionError("ffprobe 返回了无法解析的 MJPEG 数据") from exc

    streams = data.get("streams") or []
    if streams:
        stream = streams[0]
        width = stream.get("width")
        height = stream.get("height")
        if width is not None and height is not None and (width != OUT_W or height != OUT_H):
            raise ConversionError(
                "生成的视频尺寸异常：{}x{}（期望 {}x{}）".format(width, height, OUT_W, OUT_H)
            )

    positions: list[int] = []
    for packet in data.get("packets") or []:
        pos = packet.get("pos")
        if pos is None:
            continue
        pos = int(pos)
        if positions and pos <= positions[-1]:
            raise ConversionError("生成的 MJPEG 帧偏移不是严格递增，文件可能损坏")
        positions.append(pos)
    if not positions:
        raise ConversionError("生成的 MJPEG 中没有任何视频帧")

    size = mjpeg_path.stat().st_size
    if size <= 0:
        raise ConversionError("生成的 MJPEG 为空")
    if size >= 2 ** 32:
        raise ConversionError(
            "生成的 MJPEG 超过 FAT32 单文件上限 4 GiB−1，请降低帧率或裁剪视频"
        )
    if any(pos >= size for pos in positions):
        raise ConversionError("ffprobe 返回了越界的帧偏移")

    frame_us = round(1_000_000 / fps)
    step = max(1, round(fps * 1.0))
    checkpoints = positions[::step]
    header = VIX_HEADER.pack(
        VIX_MAGIC,
        VIX_VERSION,
        0,
        frame_us,
        len(positions),
        step,
        len(checkpoints),
        size,
    )
    with open(vix_path, "wb") as output:
        output.write(header)
        output.write(struct.pack("<{}I".format(len(checkpoints)), *checkpoints))
    return len(positions), len(checkpoints)


def _remove_path(path: Path) -> None:
    for _ in range(3):
        try:
            if path.is_dir():
                shutil.rmtree(path)
            elif path.exists():
                path.unlink()
            return
        except OSError:
            time.sleep(0.1)


def _commit_output(staging: Path, final_dir: Path, overwrite: bool) -> None:
    backup: Optional[Path] = None
    if final_dir.exists():
        if not overwrite:
            raise OutputExistsError("输出文件夹已存在：{}".format(final_dir))
        backup = final_dir.with_name(".{}.old-{}".format(final_dir.name, uuid.uuid4().hex[:8]))
        try:
            final_dir.rename(backup)
        except OSError as exc:
            backup = None
            raise ConversionError("无法替换已有输出文件夹：{}".format(exc)) from exc
    try:
        staging.rename(final_dir)
    except OSError as exc:
        if backup is not None and not final_dir.exists():
            try:
                backup.rename(final_dir)
            except OSError:
                pass
        raise ConversionError("无法写入最终输出文件夹：{}".format(exc)) from exc
    if backup is not None:
        _remove_path(backup)


def convert_video(
    options: ConvertOptions,
    progress_cb: Optional[ProgressCallback] = None,
    cancel_event: Optional[threading.Event] = None,
    log_cb: Optional[LogCallback] = None,
) -> ConvertResult:
    """执行完整转换。失败时清理临时文件并抛出 ConversionError/ConversionCancelled。"""
    started = time.monotonic()

    def log(message: str) -> None:
        if log_cb:
            log_cb(message)

    input_path = Path(options.input_path)
    output_root = Path(options.output_root)
    if not input_path.is_file():
        raise ConversionError("输入视频不存在：{}".format(input_path))
    if not output_root.exists():
        try:
            output_root.mkdir(parents=True, exist_ok=True)
        except OSError as exc:
            raise ConversionError("无法创建输出目录：{}".format(exc)) from exc
    if not output_root.is_dir():
        raise ConversionError("输出目录不是文件夹：{}".format(output_root))

    ffmpeg, ffprobe = find_ffmpeg_tools()
    if cancel_event is not None and cancel_event.is_set():
        raise ConversionCancelled("已取消")

    log("读取视频信息：{}".format(input_path.name))
    info = probe_input(input_path, ffprobe)
    log(
        "输入：{}x{}，时长 {:.2f} 秒，{}音轨".format(
            info.width, info.height, info.duration,
            "有" if info.has_audio else "无",
        )
    )

    stem = output_stem(options.title, options.fps)
    final_dir = output_root / stem
    if final_dir.exists() and not options.overwrite:
        raise OutputExistsError("输出文件夹已存在：{}".format(final_dir))

    staging = output_root / ".hmptool_tmp_{}".format(uuid.uuid4().hex[:10])
    try:
        staging.mkdir()
    except OSError as exc:
        raise ConversionError("无法创建临时输出目录：{}".format(exc)) from exc

    mjpeg_path = staging / (stem + ".mjpeg")
    wav_path = staging / (stem + ".wav")
    vix_path = staging / (stem + ".vix")
    produced_wav: Optional[Path] = None
    try:
        # 1) 视频：460x460 等比缩放+补黑边，目标帧率，baseline MJPEG。
        log("转换视频为 460x460 MJPEG（{}fps）...".format(options.fps))
        video_filter = (
            "scale={w}:{h}:force_original_aspect_ratio=decrease:"
            "force_divisible_by=2:flags=lanczos,"
            "pad={w}:{h}:(ow-iw)/2:(oh-ih)/2:black,"
            "setsar=1,format=yuvj420p"
        ).format(w=OUT_W, h=OUT_H)
        _run_ffmpeg(
            [
                str(ffmpeg),
                "-hide_banner",
                "-nostdin",
                "-loglevel", "warning",
                "-progress", "pipe:1",
                "-nostats",
                "-y",
                "-i", str(input_path),
                "-map", "0:{}".format(info.video_index),
                "-an", "-sn", "-dn",
                "-vf", video_filter,
                "-r", str(options.fps),
                "-c:v", "mjpeg",
                "-q:v", "1",
                "-pix_fmt", "yuvj420p",
                "-f", "mjpeg",
                str(mjpeg_path),
            ],
            duration=info.duration,
            phase="video",
            progress_cb=progress_cb,
            cancel_event=cancel_event,
        )
        if not mjpeg_path.is_file() or mjpeg_path.stat().st_size <= 0:
            raise ConversionError("FFmpeg 未生成有效的 MJPEG 文件")
        if mjpeg_path.stat().st_size >= 2 ** 32:
            raise ConversionError(
                "生成的 MJPEG 超过 FAT32 单文件上限 4 GiB−1，请降低帧率或裁剪视频"
            )

        # 2) 音轨：仅当源有音频时输出 48kHz/16-bit/立体声标准 PCM WAV。
        if info.has_audio:
            log("转换音轨为 48kHz/16-bit/立体声 WAV...")
            _run_ffmpeg(
                [
                    str(ffmpeg),
                    "-hide_banner",
                    "-nostdin",
                    "-loglevel", "warning",
                    "-progress", "pipe:1",
                    "-nostats",
                    "-y",
                    "-i", str(input_path),
                    "-map", "0:{}".format(info.audio_index),
                    "-vn", "-sn", "-dn",
                    "-ac", str(AUDIO_CHANNELS),
                    "-ar", str(AUDIO_RATE),
                    "-c:a", "pcm_s16le",
                    "-f", "wav",
                    str(wav_path),
                ],
                duration=info.duration,
                phase="audio",
                progress_cb=progress_cb,
                cancel_event=cancel_event,
            )
            if not wav_path.is_file() or wav_path.stat().st_size <= 0:
                raise ConversionError("FFmpeg 未生成有效的 WAV 文件")
            produced_wav = wav_path
        else:
            log("源视频没有音轨，跳过 WAV")

        if cancel_event is not None and cancel_event.is_set():
            raise ConversionCancelled("已取消")

        # 3) 索引与输出校验。
        log("生成 .vix 帧索引...")
        if progress_cb:
            progress_cb("index", 0.0)
        frames, checkpoints = _build_vix(
            ffprobe, mjpeg_path, options.fps, vix_path, cancel_event
        )
        if progress_cb:
            progress_cb("index", 1.0)
        log("索引完成：{} 帧，{} 个检查点".format(frames, checkpoints))

        if cancel_event is not None and cancel_event.is_set():
            raise ConversionCancelled("已取消")

        # 4) 全部成功后再替换最终输出目录。
        if progress_cb:
            progress_cb("finalize", 0.0)
        _commit_output(staging, final_dir, options.overwrite)
        if progress_cb:
            progress_cb("finalize", 1.0)
        elapsed = time.monotonic() - started
        log("转换完成：{}".format(final_dir))
        return ConvertResult(
            output_dir=final_dir,
            mjpeg_path=final_dir / mjpeg_path.name,
            wav_path=(final_dir / wav_path.name) if produced_wav is not None else None,
            vix_path=final_dir / vix_path.name,
            duration=info.duration,
            elapsed=elapsed,
        )
    except ConversionCancelled:
        _remove_path(staging)
        raise
    except ConversionError:
        _remove_path(staging)
        raise
    except Exception as exc:
        _remove_path(staging)
        raise ConversionError("转换失败：{}".format(exc)) from exc


# ============================ 封面转换 ============================


def _inspect_baseline_jpeg(path: Path) -> tuple[int, int]:
    """检查生成的 JPEG 是否为 8-bit 3 分量 baseline（SOF0），返回宽高。"""
    data = path.read_bytes()
    if len(data) < 4 or data[:2] != b"\xff\xd8":
        raise ConversionError("FFmpeg 未生成有效的 JPEG 文件")
    i = 2
    while i + 3 < len(data):
        if data[i] != 0xFF:
            i += 1
            continue
        marker = data[i + 1]
        if marker in (0xD8, 0xD9) or 0xD0 <= marker <= 0xD7 or marker == 0xFF:
            i += 2 if marker != 0xFF else 1
            continue
        if i + 4 > len(data):
            break
        length = int.from_bytes(data[i + 2:i + 4], "big")
        if length < 2:
            break
        if marker == 0xDA:
            break
        if marker in (0xC0, 0xC1, 0xC2):
            if marker != 0xC0:
                raise ConversionError("生成的 JPEG 不是 baseline 编码")
            if i + 10 > len(data):
                break
            precision = data[i + 4]
            height = int.from_bytes(data[i + 5:i + 7], "big")
            width = int.from_bytes(data[i + 7:i + 9], "big")
            components = data[i + 9]
            if precision != 8 or components != 3:
                raise ConversionError("生成的 JPEG 色彩格式不受支持")
            return width, height
        i += 2 + length
    raise ConversionError("生成的 JPEG 缺少 SOF 标记")


def _run_ffmpeg_image(args: list[str], cancel_event: Optional[threading.Event]) -> None:
    try:
        proc = subprocess.Popen(
            args,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            errors="replace",
            creationflags=_windows_hidden_flag(),
        )
    except FileNotFoundError as exc:
        raise ConversionError("无法启动 FFmpeg：{}".format(exc)) from exc
    except OSError as exc:
        raise ConversionError("无法启动 FFmpeg：{}".format(exc)) from exc

    cancelled = False
    while proc.poll() is None:
        if cancel_event is not None and cancel_event.is_set():
            cancelled = True
            try:
                proc.terminate()
            except OSError:
                pass
            break
        time.sleep(0.05)
    try:
        _, stderr = proc.communicate(timeout=3 if not cancelled else 5)
    except subprocess.TimeoutExpired:
        proc.kill()
        try:
            _, stderr = proc.communicate(timeout=3)
        except subprocess.TimeoutExpired:
            stderr = ""
    if cancelled:
        raise ConversionCancelled("已取消")
    if proc.returncode != 0:
        detail = (stderr or "").strip()[-800:]
        raise ConversionError(
            "FFmpeg 图片转换失败{}".format("：\n" + detail if detail else "（返回码 {}）".format(proc.returncode))
        )


def _fit_image_filter(width: int, height: int) -> str:
    return (
        "scale={w}:{h}:force_original_aspect_ratio=decrease:"
        "force_divisible_by=2:flags=lanczos,"
        "pad={w}:{h}:(ow-iw)/2:(oh-ih)/2:black,"
        "setsar=1,format=yuvj420p"
    ).format(w=width, h=height)


def _crop_square_filter(size: int) -> str:
    # 先按短边等比放大到覆盖目标尺寸，再居中裁出正方形；等价于“裁剪为正方形后缩放”。
    return (
        "scale={s}:{s}:force_original_aspect_ratio=increase:flags=lanczos,"
        "crop={s}:{s}:(iw-{s})/2:(ih-{s})/2,"
        "setsar=1,format=yuvj420p"
    ).format(s=size)


def _encode_image_to_temp(
    ffmpeg: Path,
    source: Path,
    filter_graph: str,
    width: int,
    height: int,
    max_bytes: int,
    temp_path: Path,
    cancel_event: Optional[threading.Event],
) -> int:
    """编码并校验单张图片，返回最终 JPEG 字节数；超限时逐级降低质量重试。"""
    last_size = 0
    for quality in COVER_QUALITIES:
        if cancel_event is not None and cancel_event.is_set():
            raise ConversionCancelled("已取消")
        if temp_path.exists():
            _remove_path(temp_path)
        _run_ffmpeg_image(
            [
                str(ffmpeg),
                "-hide_banner",
                "-nostdin",
                "-loglevel", "error",
                "-y",
                "-i", str(source),
                "-frames:v", "1",
                "-vf", filter_graph,
                "-c:v", "mjpeg",
                "-q:v", str(quality),
                "-pix_fmt", "yuvj420p",
                "-f", "mjpeg",
                str(temp_path),
            ],
            cancel_event,
        )
        if not temp_path.is_file() or temp_path.stat().st_size <= 0:
            raise ConversionError("FFmpeg 未生成有效的图片文件")
        last_size = temp_path.stat().st_size
        out_w, out_h = _inspect_baseline_jpeg(temp_path)
        if out_w != width or out_h != height:
            raise ConversionError(
                "生成的图片尺寸异常：{}x{}（期望 {}x{}）".format(
                    out_w, out_h, width, height
                )
            )
        if last_size <= max_bytes:
            return last_size
    raise ConversionError(
        "生成的 JPEG 超过大小上限 {} KiB（{} 字节）".format(
            max_bytes // 1024, last_size
        )
    )


def convert_cover_file(
    source: Path,
    cover_type: str | CoverSpec,
    cancel_event: Optional[threading.Event] = None,
) -> CoverItemResult:
    """转换单张图片并直接替换原图（或输出同名 .jpg 后删除原图）。"""
    spec = get_cover_spec(cover_type)
    source = Path(source)
    if cancel_event is not None and cancel_event.is_set():
        raise ConversionCancelled("已取消")
    if not source.is_file():
        raise ConversionError("图片不存在：{}".format(source))
    if not is_image_path(source):
        raise ConversionError("不是支持的图片格式：{}".format(source.name))

    target, in_place = cover_target_path(source)
    if not in_place and target.exists():
        return CoverItemResult(
            source=source,
            target=target,
            status="skipped",
            message="同名 .jpg 已存在，为避免覆盖已跳过：{}".format(target.name),
        )

    ffmpeg, _ = find_ffmpeg_tools()
    temp_path = source.parent / (".hmptool_img_{}.tmp".format(uuid.uuid4().hex[:10]))
    video_filter = _fit_image_filter(spec.width, spec.height)

    try:
        last_size = _encode_image_to_temp(
            ffmpeg, source, video_filter, spec.width, spec.height,
            spec.max_bytes, temp_path, cancel_event,
        )

        if cancel_event is not None and cancel_event.is_set():
            raise ConversionCancelled("已取消")
        try:
            os.replace(temp_path, target)
        except OSError as exc:
            raise ConversionError("无法写入目标图片：{}".format(exc)) from exc
        if not in_place:
            try:
                source.unlink()
            except OSError as exc:
                raise ConversionError(
                    "已生成 {}，但删除原文件失败：{}".format(target.name, exc)
                ) from exc
        return CoverItemResult(
            source=source,
            target=target,
            status="converted",
            message="已替换为 {}（{}x{} JPEG，{} 字节）".format(
                target.name, spec.width, spec.height, last_size
            ),
        )
    except ConversionCancelled:
        _remove_path(temp_path)
        raise
    except ConversionError:
        _remove_path(temp_path)
        raise
    except Exception as exc:
        _remove_path(temp_path)
        raise ConversionError("图片转换失败：{}".format(exc)) from exc


def _run_image_batch(
    sources: list[Path],
    convert_one: Callable[[Path, Optional[threading.Event]], CoverItemResult],
    phase: str,
    progress_cb: Optional[ProgressCallback],
    cancel_event: Optional[threading.Event],
    log_cb: Optional[LogCallback],
) -> CoverBatchResult:
    sources = [Path(p) for p in sources]
    total = len(sources)
    if total == 0:
        raise ConversionError("没有找到可转换的图片文件")

    def log(message: str) -> None:
        if log_cb:
            log_cb(message)

    items: list[CoverItemResult] = []
    converted = skipped = failed = 0
    cancelled = False
    for index, source in enumerate(sources):
        if cancel_event is not None and cancel_event.is_set():
            cancelled = True
            break
        log("[{}/{}] {}".format(index + 1, total, source))
        try:
            item = convert_one(source, cancel_event)
        except ConversionCancelled:
            cancelled = True
            break
        except ConversionError as exc:
            item = CoverItemResult(source=source, target=None, status="failed", message=str(exc))
        items.append(item)
        if item.status == "converted":
            converted += 1
            log("  " + item.message)
        elif item.status == "skipped":
            skipped += 1
            log("  跳过：" + item.message)
        else:
            failed += 1
            log("  失败：" + item.message)
        if progress_cb:
            progress_cb(phase, (index + 1) / total)

    return CoverBatchResult(
        total=total,
        converted=converted,
        skipped=skipped,
        failed=failed,
        cancelled=cancelled,
        items=items,
    )


def convert_cover_images(
    sources: list[Path],
    cover_type: str | CoverSpec,
    progress_cb: Optional[ProgressCallback] = None,
    cancel_event: Optional[threading.Event] = None,
    log_cb: Optional[LogCallback] = None,
) -> CoverBatchResult:
    """批量转换图片；单张失败不影响其他文件，取消时返回已完成结果。"""
    spec = get_cover_spec(cover_type)
    return _run_image_batch(
        sources,
        lambda source, event: convert_cover_file(source, spec, event),
        "cover",
        progress_cb,
        cancel_event,
        log_cb,
    )


# ============================ 普通图片转换 ============================


def _unique_output_path(output_root: Path, stem: str) -> Path:
    """平铺输出时避免覆盖已有文件：同名时依次尝试 _1、_2…。"""
    candidate = output_root / (stem + ".jpg")
    index = 0
    while candidate.exists():
        index += 1
        if index > 100000:
            raise ConversionError("无法为 {} 生成唯一的输出文件名".format(stem))
        candidate = output_root / "{}_{}.jpg".format(stem, index)
    return candidate


def convert_picture_file(
    source: Path,
    options: PictureOptions,
    cancel_event: Optional[threading.Event] = None,
) -> CoverItemResult:
    """转换单张普通图片为 460x460 JPEG。

    direct_replace=True 时直接替换原图片（与封面规则一致）；
    否则平铺输出到 options.output_root，同名自动追加 _1、_2 等后缀。
    """
    source = Path(source)
    if cancel_event is not None and cancel_event.is_set():
        raise ConversionCancelled("已取消")
    if not source.is_file():
        raise ConversionError("图片不存在：{}".format(source))
    if not is_image_path(source):
        raise ConversionError("不是支持的图片格式：{}".format(source.name))
    if options.crop_mode not in ("crop", "fit"):
        raise ConversionError("未知的图片缩放方式：{}".format(options.crop_mode))

    spec = PICTURE_SPEC
    filter_graph = (
        _crop_square_filter(spec.width)
        if options.crop_mode == "crop"
        else _fit_image_filter(spec.width, spec.height)
    )
    ffmpeg, _ = find_ffmpeg_tools()

    if options.direct_replace:
        target, in_place = cover_target_path(source)
        if not in_place and target.exists():
            return CoverItemResult(
                source=source,
                target=target,
                status="skipped",
                message="同名 .jpg 已存在，为避免覆盖已跳过：{}".format(target.name),
            )
        temp_path = source.parent / (".hmptool_img_{}.tmp".format(uuid.uuid4().hex[:10]))
        try:
            last_size = _encode_image_to_temp(
                ffmpeg, source, filter_graph, spec.width, spec.height,
                spec.max_bytes, temp_path, cancel_event,
            )
            if cancel_event is not None and cancel_event.is_set():
                raise ConversionCancelled("已取消")
            try:
                os.replace(temp_path, target)
            except OSError as exc:
                raise ConversionError("无法写入目标图片：{}".format(exc)) from exc
            if not in_place:
                try:
                    source.unlink()
                except OSError as exc:
                    raise ConversionError(
                        "已生成 {}，但删除原文件失败：{}".format(target.name, exc)
                    ) from exc
            return CoverItemResult(
                source=source,
                target=target,
                status="converted",
                message="已替换为 {}（{}x{} JPEG，{} 字节）".format(
                    target.name, spec.width, spec.height, last_size
                ),
            )
        except ConversionCancelled:
            _remove_path(temp_path)
            raise
        except ConversionError:
            _remove_path(temp_path)
            raise
        except Exception as exc:
            _remove_path(temp_path)
            raise ConversionError("图片转换失败：{}".format(exc)) from exc

    if options.output_root is None:
        raise ConversionError("未开启直接替换时必须指定输出目录")
    output_root = Path(options.output_root)
    if not output_root.exists():
        try:
            output_root.mkdir(parents=True, exist_ok=True)
        except OSError as exc:
            raise ConversionError("无法创建输出目录：{}".format(exc)) from exc
    if not output_root.is_dir():
        raise ConversionError("输出目录不是文件夹：{}".format(output_root))

    target = _unique_output_path(output_root, source.stem)
    temp_path = output_root / (".hmptool_img_{}.tmp".format(uuid.uuid4().hex[:10]))
    try:
        last_size = _encode_image_to_temp(
            ffmpeg, source, filter_graph, spec.width, spec.height,
            spec.max_bytes, temp_path, cancel_event,
        )
        if cancel_event is not None and cancel_event.is_set():
            raise ConversionCancelled("已取消")
        try:
            os.replace(temp_path, target)
        except OSError as exc:
            raise ConversionError("无法写入输出图片：{}".format(exc)) from exc
        return CoverItemResult(
            source=source,
            target=target,
            status="converted",
            message="已生成 {}（{}x{} JPEG，{} 字节）".format(
                target.name, spec.width, spec.height, last_size
            ),
        )
    except ConversionCancelled:
        _remove_path(temp_path)
        raise
    except ConversionError:
        _remove_path(temp_path)
        raise
    except Exception as exc:
        _remove_path(temp_path)
        raise ConversionError("图片转换失败：{}".format(exc)) from exc


def convert_picture_images(
    sources: list[Path],
    options: PictureOptions,
    progress_cb: Optional[ProgressCallback] = None,
    cancel_event: Optional[threading.Event] = None,
    log_cb: Optional[LogCallback] = None,
) -> CoverBatchResult:
    """批量转换普通图片为 460x460 JPEG。"""
    return _run_image_batch(
        sources,
        lambda source, event: convert_picture_file(source, options, event),
        "picture",
        progress_cb,
        cancel_event,
        log_cb,
    )


# ============================ 锁屏动画转换 ============================


def _lock_frame_end(data: bytes, size: int, start: int) -> int:
    """按固件 main/lock_animation.c 的 frame_end() 规则严格校验单帧。"""
    if start > size or size - start < 4 or data[start] != 0xFF or data[start + 1] != 0xD8:
        raise ConversionError("锁屏动画存在无效帧起始")
    p = start + 2
    have_sof = False
    while p < size:
        if data[p] != 0xFF:
            raise ConversionError("锁屏动画帧头标记无效")
        p += 1
        while p < size and data[p] == 0xFF:
            p += 1
        if p >= size:
            raise ConversionError("锁屏动画帧头被截断")
        marker = data[p]
        p += 1
        if marker == 0 or marker == 0xD8 or marker == 0xD9 or (0xD0 <= marker <= 0xD7):
            raise ConversionError("锁屏动画帧头包含非法标记 0x{:02X}".format(marker))
        if size - p < 2:
            raise ConversionError("锁屏动画帧段长度被截断")
        length = (data[p] << 8) | data[p + 1]
        if length < 2 or length > size - p:
            raise ConversionError("锁屏动画帧段长度无效")
        body = p + 2
        if 0xC0 <= marker <= 0xCF and marker not in (0xC4, 0xC8, 0xCC):
            if (
                marker != 0xC0
                or have_sof
                or length != 17
                or data[body] != 8
                or ((data[body + 1] << 8) | data[body + 2]) != LOCK_ANIMATION_HEIGHT
                or ((data[body + 3] << 8) | data[body + 4]) != LOCK_ANIMATION_WIDTH
                or data[body + 5] != 3
                or data[body + 7] not in (0x11, 0x21, 0x22)
                or data[body + 10] != 0x11
                or data[body + 13] != 0x11
            ):
                raise ConversionError("锁屏动画帧不是 460x460 baseline JPEG 或采样格式不受支持")
            have_sof = True
        p += length
        if marker != 0xDA:
            continue
        if (
            not have_sof
            or length != 12
            or data[body] != 3
            or data[body + 7] != 0
            or data[body + 8] != 63
            or data[body + 9] != 0
        ):
            raise ConversionError("锁屏动画帧 SOS 段不是标准 baseline 格式")
        while p < size:
            if data[p] != 0xFF:
                p += 1
                continue
            p += 1
            while p < size and data[p] == 0xFF:
                p += 1
            if p >= size:
                raise ConversionError("锁屏动画帧数据被截断")
            code = data[p]
            p += 1
            if code == 0 or (0xD0 <= code <= 0xD7):
                continue
            if code == 0xD9:
                return p
            raise ConversionError("锁屏动画帧熵编码数据无效")
        raise ConversionError("锁屏动画帧缺少 EOI 结束标记")
    raise ConversionError("锁屏动画帧缺少 SOS/EOI")


def validate_lock_animation(path: Path) -> int:
    """校验锁屏动画文件并返回帧数（规则与固件 validate_animation 一致）。"""
    path = Path(path)
    data = path.read_bytes()
    size = len(data)
    if size <= 0:
        raise ConversionError("锁屏动画文件为空")
    if size > LOCK_ANIMATION_MAX_BYTES:
        raise ConversionError(
            "锁屏动画文件大小为 {} 字节，超过 4 MiB（{} 字节）上限；"
            "未自动降低质量，请缩短视频时长或更换素材".format(
                size, LOCK_ANIMATION_MAX_BYTES
            )
        )
    p = 0
    frames = 0
    while p < size:
        while p < size and data[p] in (0, 0x20, 0x0D, 0x0A, 0x09):
            p += 1
        if p >= size:
            break
        p = _lock_frame_end(data, size, p)
        frames += 1
    if frames <= 0:
        raise ConversionError("锁屏动画不包含任何有效帧")
    if frames > LOCK_ANIMATION_MAX_FRAMES:
        raise ConversionError(
            "锁屏动画为 {} 帧（{:.2f} 秒），超过 {} 秒上限".format(
                frames, frames / LOCK_ANIMATION_FPS, LOCK_ANIMATION_MAX_SECONDS
            )
        )
    return frames


def convert_lock_animation(
    options: LockAnimationOptions,
    progress_cb: Optional[ProgressCallback] = None,
    cancel_event: Optional[threading.Event] = None,
    log_cb: Optional[LogCallback] = None,
) -> LockAnimationResult:
    """将任意 FFmpeg 可解码视频转换为锁屏动画 000.mjpeg（单文件）。

    约束：460x460、居中裁剪填满、60fps、≤4 秒、≤4 MiB、baseline JPEG；
    初始质量固定 q:v 1；超过 4 MiB 时自动降低质量重试，最低质量仍超限则报错。
    """
    started = time.monotonic()

    def log(message: str) -> None:
        if log_cb:
            log_cb(message)

    input_path = Path(options.input_path)
    output_root = Path(options.output_root)
    if not input_path.is_file():
        raise ConversionError("输入视频不存在：{}".format(input_path))
    if not output_root.exists():
        try:
            output_root.mkdir(parents=True, exist_ok=True)
        except OSError as exc:
            raise ConversionError("无法创建输出目录：{}".format(exc)) from exc
    if not output_root.is_dir():
        raise ConversionError("输出目录不是文件夹：{}".format(output_root))

    ffmpeg, ffprobe = find_ffmpeg_tools()
    if cancel_event is not None and cancel_event.is_set():
        raise ConversionCancelled("已取消")

    log("读取视频信息：{}".format(input_path.name))
    info = probe_input(input_path, ffprobe)
    if not math.isfinite(info.duration) or info.duration <= 0:
        raise ConversionError(
            "无法读取视频时长，无法检查锁屏动画 {:.0f} 秒上限".format(
                LOCK_ANIMATION_MAX_SECONDS
            )
        )
    if info.duration > LOCK_ANIMATION_MAX_SECONDS:
        raise ConversionError(
            "视频时长 {:.2f} 秒超过锁屏动画上限 {:.0f} 秒，请先裁剪视频".format(
                info.duration, LOCK_ANIMATION_MAX_SECONDS
            )
        )
    # 按探测到的时长精确限制输出帧数，避免 FFmpeg 因时间戳取整/补齐产生额外帧。
    # 原始 MJPEG 没有帧率元数据，设备固定按 60fps 播放，帧数÷60 才是实际时长。
    target_frames = max(
        1,
        min(
            LOCK_ANIMATION_MAX_FRAMES,
            int(round(info.duration * LOCK_ANIMATION_FPS)),
        ),
    )
    log(
        "输入：{}x{}，时长 {:.2f} 秒，{}音轨（锁屏动画会忽略音频）".format(
            info.width, info.height, info.duration,
            "有" if info.has_audio else "无",
        )
    )
    log(
        "按 60fps 计算输出帧数：{} 帧（约 {:.2f} 秒）".format(
            target_frames, target_frames / LOCK_ANIMATION_FPS
        )
    )

    output_path = output_root / LOCK_ANIMATION_FILENAME
    if output_path.exists() and not options.overwrite:
        raise OutputExistsError("输出文件已存在：{}".format(output_path))

    temp_path = output_root / (".hmptool_lock_{}.tmp".format(uuid.uuid4().hex[:10]))
    try:
        initial_size = 0
        chosen_quality = LOCK_ANIMATION_QUALITY
        chosen_size = 0
        for attempt_index, quality in enumerate(LOCK_ANIMATION_QUALITY_LADDER):
            if cancel_event is not None and cancel_event.is_set():
                raise ConversionCancelled("已取消")
            if temp_path.exists():
                _remove_path(temp_path)
            if attempt_index == 0:
                log("转换锁屏动画为 460x460 / 60fps MJPEG（居中裁剪填满，初始质量 q:v {}）...".format(
                    quality
                ))
            else:
                log("自动降低质量重试：q:v {}...".format(quality))

            # 多次重试时让进度单调推进（每次重试占剩余区间的一半）。
            span = 0.5 ** (attempt_index + 1)
            base = 1.0 - 2.0 * span

            def attempt_progress(phase: str, fraction: float, _base=base, _span=span) -> None:
                if progress_cb:
                    progress_cb(phase, min(0.999, _base + fraction * _span))

            _run_ffmpeg(
                [
                    str(ffmpeg),
                    "-hide_banner",
                    "-nostdin",
                    "-loglevel", "warning",
                    "-progress", "pipe:1",
                    "-nostats",
                    "-y",
                    "-i", str(input_path),
                    "-map", "0:{}".format(info.video_index),
                    "-an", "-sn", "-dn",
                    "-vf", _crop_square_filter(LOCK_ANIMATION_WIDTH),
                    "-r", str(LOCK_ANIMATION_FPS),
                    "-frames:v", str(target_frames),
                    "-c:v", "mjpeg",
                    "-q:v", str(quality),
                    "-pix_fmt", "yuvj420p",
                    "-f", "mjpeg",
                    str(temp_path),
                ],
                duration=info.duration,
                phase="lock",
                progress_cb=attempt_progress,
                cancel_event=cancel_event,
            )
            if not temp_path.is_file() or temp_path.stat().st_size <= 0:
                raise ConversionError("FFmpeg 未生成有效的锁屏动画文件")
            if cancel_event is not None and cancel_event.is_set():
                raise ConversionCancelled("已取消")

            size = temp_path.stat().st_size
            if attempt_index == 0:
                initial_size = size
            if size <= LOCK_ANIMATION_MAX_BYTES:
                chosen_quality = quality
                chosen_size = size
                break
            log(
                "q:v {} 输出 {} 字节（{:.2f} MiB），超过 4 MiB 上限（{} 字节）".format(
                    quality, size, size / (1024 * 1024), LOCK_ANIMATION_MAX_BYTES
                )
            )
        else:
            raise ConversionError(
                "已自动降低质量到最低 q:v {}，生成的锁屏动画仍为 {} 字节，"
                "超过 4 MiB 上限（{} 字节）；请缩短视频时长或更换素材".format(
                    LOCK_ANIMATION_QUALITY_LADDER[-1],
                    temp_path.stat().st_size if temp_path.is_file() else 0,
                    LOCK_ANIMATION_MAX_BYTES,
                )
            )

        frames = validate_lock_animation(temp_path)
        duration = frames / LOCK_ANIMATION_FPS
        lowered = chosen_quality != LOCK_ANIMATION_QUALITY_LADDER[0]
        if lowered:
            log(
                "已自动降低质量：q:v {}（初始 {} 字节 {:.2f} MiB）→ q:v {}（{} 字节 {:.2f} MiB）".format(
                    LOCK_ANIMATION_QUALITY_LADDER[0], initial_size,
                    initial_size / (1024 * 1024), chosen_quality,
                    chosen_size, chosen_size / (1024 * 1024),
                )
            )
        log(
            "校验通过：{} 帧（{:.2f} 秒），{} 字节（{:.2f} MiB），最终质量 q:v {}".format(
                frames, duration, chosen_size, chosen_size / (1024 * 1024),
                chosen_quality,
            )
        )

        if cancel_event is not None and cancel_event.is_set():
            raise ConversionCancelled("已取消")
        try:
            os.replace(temp_path, output_path)
        except OSError as exc:
            raise ConversionError("无法写入锁屏动画文件：{}".format(exc)) from exc
        log("转换完成：{}（用时 {:.1f} 秒）".format(output_path, time.monotonic() - started))
        return LockAnimationResult(
            output_path=output_path,
            size=chosen_size,
            frames=frames,
            duration=duration,
            quality=chosen_quality,
            initial_size=initial_size,
            lowered=lowered,
        )
    except ConversionCancelled:
        _remove_path(temp_path)
        raise
    except ConversionError:
        _remove_path(temp_path)
        raise
    except Exception as exc:
        _remove_path(temp_path)
        raise ConversionError("锁屏动画转换失败：{}".format(exc)) from exc
