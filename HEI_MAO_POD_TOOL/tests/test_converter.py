"""converter.py 的端到端测试（使用本机 ffmpeg/ffprobe，不依赖 pytest）。"""

from __future__ import annotations

import json
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import unittest
from pathlib import Path
from unittest import mock

TOOL_DIR = Path(__file__).resolve().parents[1]
if str(TOOL_DIR) not in sys.path:
    sys.path.insert(0, str(TOOL_DIR))

import converter  # noqa: E402


def _run_ffmpeg(args: list[str]) -> None:
    subprocess.run(
        ["ffmpeg", "-hide_banner", "-loglevel", "error", "-y"] + args,
        check=True,
    )


def _first_jpeg_info(path: Path) -> tuple[int, int, int, bool]:
    """返回第一帧 (SOF marker, width, height, components)，并判断是否 baseline SOF0。"""
    data = path.read_bytes()
    start = data.find(b"\xff\xd8")
    if start < 0:
        raise AssertionError("no JPEG SOI")
    i = start + 2
    while i + 3 < len(data):
        if data[i] != 0xFF:
            i += 1
            continue
        marker = data[i + 1]
        if marker in (0xD8, 0xD9) or 0xD0 <= marker <= 0xD7:
            i += 2
            continue
        if marker == 0xDA:  # SOS：图像数据开始
            break
        length = int.from_bytes(data[i + 2:i + 4], "big")
        if marker in (0xC0, 0xC1, 0xC2):
            precision = data[i + 4]
            height = int.from_bytes(data[i + 5:i + 7], "big")
            width = int.from_bytes(data[i + 7:i + 9], "big")
            components = data[i + 9]
            return marker, width, height, precision == 8 and components == 3
        i += 2 + length
    raise AssertionError("no SOF marker in first JPEG")


def _probe_json(args: list[str]) -> dict:
    proc = subprocess.run(
        ["ffprobe", "-v", "error", "-of", "json"] + args,
        capture_output=True,
        text=True,
        check=True,
    )
    return json.loads(proc.stdout)


def _sample_rgb(path: Path, x: int = 0, y: int = 0) -> tuple[int, int, int]:
    proc = subprocess.run(
        [
            "ffmpeg", "-hide_banner", "-loglevel", "error",
            "-i", str(path),
            "-vf", "format=rgb24,crop=1:1:{}:{}".format(x, y),
            "-frames:v", "1",
            "-f", "rawvideo", "-pix_fmt", "rgb24", "-",
        ],
        capture_output=True,
        check=True,
    )
    return proc.stdout[0], proc.stdout[1], proc.stdout[2]


def _read_vix(path: Path):
    data = path.read_bytes()
    header_size = converter.VIX_HEADER.size
    header = converter.VIX_HEADER.unpack(data[:header_size])
    count = header[6]
    offsets = struct.unpack("<{}I".format(count), data[header_size:])
    return header, offsets


class ConverterTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        try:
            cls.ffmpeg, cls.ffprobe = converter.find_ffmpeg_tools()
        except converter.ConversionError as exc:
            raise unittest.SkipTest(str(exc))
        cls._tmp = tempfile.TemporaryDirectory(prefix="hmptool_test_")
        cls.tmp = Path(cls._tmp.name)
        cls.sample_av = cls.tmp / "sample_av.mkv"
        cls.sample_no_audio = cls.tmp / "portrait_no_audio.mkv"

        _run_ffmpeg(
            [
                "-f", "lavfi", "-i", "testsrc2=size=320x240:rate=30:duration=1.2",
                "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=44100:duration=1.2",
                "-c:v", "mpeg4", "-q:v", "5", "-pix_fmt", "yuv420p",
                "-c:a", "pcm_s16le", "-shortest",
                str(cls.sample_av),
            ]
        )
        _run_ffmpeg(
            [
                "-f", "lavfi", "-i", "testsrc2=size=180x320:rate=30:duration=1.0",
                "-c:v", "mpeg4", "-q:v", "5", "-pix_fmt", "yuv420p", "-an",
                str(cls.sample_no_audio),
            ]
        )

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmp.cleanup()

    def _fresh_out(self, name: str) -> Path:
        path = self.tmp / name
        if path.exists():
            shutil.rmtree(path)
        path.mkdir()
        return path

    def test_convert_with_audio_and_vix(self) -> None:
        out_root = self._fresh_out("out_av")
        progress: list[tuple[str, float]] = []
        logs: list[str] = []
        result = converter.convert_video(
            converter.ConvertOptions(
                input_path=self.sample_av,
                output_root=out_root,
                title="测试视频",
                fps=24,
            ),
            progress_cb=lambda phase, frac: progress.append((phase, frac)),
            log_cb=logs.append,
        )
        self.assertEqual(result.output_dir.name, "测试视频_24fps")
        self.assertEqual(result.mjpeg_path.name, "测试视频_24fps.mjpeg")
        self.assertEqual(result.wav_path.name, "测试视频_24fps.wav")
        self.assertEqual(result.vix_path.name, "测试视频_24fps.vix")
        self.assertTrue(result.mjpeg_path.is_file())
        self.assertTrue(result.wav_path.is_file())
        self.assertTrue(result.vix_path.is_file())
        self.assertFalse(any(p.name.startswith(".hmptool_tmp_") for p in out_root.iterdir()))
        self.assertTrue(any(phase == "video" for phase, _ in progress))
        self.assertTrue(any(phase == "index" and frac == 1.0 for phase, frac in progress))
        self.assertTrue(any("有音轨" in line for line in logs))

        # MJPEG 流规格与第一帧 baseline SOF0
        info = _probe_json(
            [
                "-f", "mjpeg", "-framerate", "24",
                "-show_entries", "stream=codec_name,width,height,pix_fmt:packet=pos",
                str(result.mjpeg_path),
            ]
        )
        stream = info["streams"][0]
        self.assertEqual(stream["codec_name"], "mjpeg")
        self.assertEqual((stream["width"], stream["height"]), (460, 460))
        marker, width, height, ok = _first_jpeg_info(result.mjpeg_path)
        self.assertEqual(marker, 0xC0)  # baseline SOF0
        self.assertTrue(ok)
        self.assertEqual((width, height), (460, 460))

        packets = info["packets"]
        positions = [int(p["pos"]) for p in packets]
        self.assertGreater(len(positions), 20)
        self.assertLessEqual(abs(len(positions) - 1.2 * 24), 4)

        # WAV 必须是标准 PCM format 1、48kHz、2ch、16-bit
        wav = result.wav_path.read_bytes()
        self.assertEqual(wav[:4], b"RIFF")
        self.assertEqual(wav[8:12], b"WAVE")
        fmt_pos = wav.find(b"fmt ")
        self.assertGreater(fmt_pos, 0)
        fmt = struct.unpack_from("<HHIIHH", wav, fmt_pos + 8)
        self.assertEqual(fmt[0], 1)  # PCM
        self.assertEqual(fmt[1], 2)
        self.assertEqual(fmt[2], 48000)
        self.assertEqual(fmt[4], 4)   # block align = 2ch * 16bit
        self.assertEqual(fmt[5], 16)
        data_pos = wav.find(b"data")
        self.assertGreater(data_pos, 0)
        data_size = struct.unpack_from("<I", wav, data_pos + 4)[0]
        self.assertAlmostEqual(data_size / (48000 * 2 * 2), 1.2, delta=0.2)

        # .vix 头与检查点
        header, offsets = _read_vix(result.vix_path)
        magic, version, reserved, frame_us, total, step, count, file_size = header
        self.assertEqual(magic, b"HMVX")
        self.assertEqual(version, 1)
        self.assertEqual(reserved, 0)
        self.assertEqual(frame_us, round(1_000_000 / 24))
        self.assertEqual(total, len(positions))
        self.assertEqual(step, 24)
        self.assertEqual(count, len(offsets))
        self.assertEqual(file_size, result.mjpeg_path.stat().st_size)
        self.assertEqual(list(offsets), positions[::24])
        self.assertTrue(all(b > a for a, b in zip(offsets, offsets[1:])))

        # 若在项目仓库内，和现有 scripts/mjpeg_index.py 交叉验证字节一致
        script = TOOL_DIR.parent / "scripts" / "mjpeg_index.py"
        if script.is_file():
            compare_dir = self._fresh_out("vix_compare")
            copy_mjpeg = compare_dir / "clip_24fps.mjpeg"
            shutil.copyfile(result.mjpeg_path, copy_mjpeg)
            subprocess.run(
                [sys.executable, str(script), str(copy_mjpeg)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertEqual(
                (compare_dir / "clip_24fps.vix").read_bytes(),
                result.vix_path.read_bytes(),
            )

    def test_convert_without_audio_and_portrait(self) -> None:
        out_root = self._fresh_out("out_no_audio")
        result = converter.convert_video(
            converter.ConvertOptions(
                input_path=self.sample_no_audio,
                output_root=out_root,
                title="竖屏",
                fps=30,
            )
        )
        self.assertIsNone(result.wav_path)
        self.assertFalse((result.output_dir / "竖屏_30fps.wav").exists())
        self.assertTrue(result.mjpeg_path.is_file())
        self.assertTrue(result.vix_path.is_file())
        info = _probe_json(
            [
                "-f", "mjpeg", "-framerate", "30",
                "-show_entries", "stream=width,height:packet=pos",
                str(result.mjpeg_path),
            ]
        )
        self.assertEqual((info["streams"][0]["width"], info["streams"][0]["height"]), (460, 460))
        marker, width, height, ok = _first_jpeg_info(result.mjpeg_path)
        self.assertEqual(marker, 0xC0)
        self.assertTrue(ok)
        self.assertEqual((width, height), (460, 460))

    def test_sanitize_and_default_title(self) -> None:
        self.assertEqual(converter.sanitize_title('  a<b>c:"d"/e\\f|g?h*  '), "a_b_c__d__e_f_g_h_")
        self.assertEqual(converter.sanitize_title("...  "), "")
        self.assertLessEqual(len(converter.sanitize_title("长" * 200)), 80)
        self.assertEqual(converter.default_title_from_path(Path("clip_24fps.mp4")), "clip")
        self.assertEqual(converter.default_title_from_path(Path("我的视频.MP4")), "我的视频")
        self.assertEqual(converter.default_title_from_path(Path("24fps.mp4")), "24fps")
        stem, files = converter.preview_output_names("我的视频", 30)
        self.assertEqual(stem, "我的视频_30fps")
        self.assertEqual(
            files,
            ["我的视频_30fps.mjpeg", "我的视频_30fps.wav", "我的视频_30fps.vix"],
        )
        with self.assertRaises(converter.ConversionError):
            converter.preview_output_names("   ", 24)
        with self.assertRaises(converter.ConversionError):
            converter.preview_output_names("x", 25)

    def test_overwrite_behavior(self) -> None:
        out_root = self._fresh_out("out_overwrite")
        options = converter.ConvertOptions(
            input_path=self.sample_no_audio,
            output_root=out_root,
            title="同名",
            fps=24,
        )
        first = converter.convert_video(options)
        marker = first.output_dir / "marker.txt"
        marker.write_text("old", encoding="utf-8")
        with self.assertRaises(converter.OutputExistsError):
            converter.convert_video(options)
        self.assertTrue(marker.exists())

        options.overwrite = True
        second = converter.convert_video(options)
        self.assertEqual(second.output_dir, first.output_dir)
        self.assertFalse(marker.exists())
        self.assertTrue(second.mjpeg_path.is_file())
        self.assertFalse(any(p.name.startswith(".hmptool_tmp_") for p in out_root.iterdir()))

    def test_cancel_before_start_cleans_up(self) -> None:
        out_root = self._fresh_out("out_cancel")
        event = threading.Event()
        event.set()
        options = converter.ConvertOptions(
            input_path=self.sample_av,
            output_root=out_root,
            title="取消测试",
            fps=24,
        )
        with self.assertRaises(converter.ConversionCancelled):
            converter.convert_video(options, cancel_event=event)
        self.assertFalse((out_root / "取消测试_24fps").exists())
        self.assertFalse(any(p.name.startswith(".hmptool_tmp_") for p in out_root.iterdir()))

    # ------------------------------------------------------------ 封面转换
    def _make_image(self, path: Path, width: int, height: int) -> Path:
        path.parent.mkdir(parents=True, exist_ok=True)
        _run_ffmpeg(
            [
                "-f", "lavfi",
                "-i", "testsrc2=size={}x{}:rate=1:duration=1".format(width, height),
                "-frames:v", "1", "-update", "1",
                str(path),
            ]
        )
        return path

    def test_music_cover_single_jpg_in_place(self) -> None:
        path = self._make_image(self._fresh_out("music_jpg") / "song.jpg", 320, 180)
        original_bytes = path.read_bytes()
        result = converter.convert_cover_file(path, "music")
        self.assertEqual(result.status, "converted")
        self.assertEqual(result.target, path)
        self.assertTrue(path.is_file())
        self.assertNotEqual(path.read_bytes(), original_bytes)
        self.assertLessEqual(path.stat().st_size, 256 * 1024)
        marker, width, height, baseline_3comp = _first_jpeg_info(path)
        self.assertEqual(marker, 0xC0)
        self.assertEqual((width, height), (240, 240))
        self.assertTrue(baseline_3comp)
        self.assertFalse(
            any(p.name.startswith(".hmptool_img_") for p in path.parent.iterdir())
        )

    def test_music_cover_png_becomes_same_name_jpg(self) -> None:
        folder = self._fresh_out("music_png")
        source = self._make_image(folder / "cover.png", 300, 200)
        result = converter.convert_cover_file(source, "music")
        self.assertEqual(result.status, "converted")
        self.assertEqual(result.target, folder / "cover.jpg")
        self.assertFalse(source.exists())
        self.assertTrue((folder / "cover.jpg").is_file())
        marker, width, height, ok = _first_jpeg_info(folder / "cover.jpg")
        self.assertEqual(marker, 0xC0)
        self.assertEqual((width, height), (240, 240))
        self.assertTrue(ok)
        self.assertLessEqual((folder / "cover.jpg").stat().st_size, 256 * 1024)

    def test_ebook_cover_folder_recursive(self) -> None:
        folder = self._fresh_out("ebook_batch")
        a = self._make_image(folder / "a.jpg", 320, 240)
        b = self._make_image(folder / "sub" / "deep" / "b.png", 240, 320)
        txt = folder / "sub" / "notes.txt"
        txt.write_text("not an image", encoding="utf-8")
        sources = converter.collect_image_files(folder)
        self.assertEqual(sources, [a, b])
        progress: list[tuple[str, float]] = []
        result = converter.convert_cover_images(
            sources,
            "ebook",
            progress_cb=lambda phase, frac: progress.append((phase, frac)),
        )
        self.assertEqual((result.total, result.converted, result.skipped, result.failed), (2, 2, 0, 0))
        self.assertFalse(result.cancelled)
        self.assertEqual(txt.read_text(encoding="utf-8"), "not an image")
        self.assertTrue(a.is_file())
        self.assertTrue((folder / "sub" / "deep" / "b.jpg").is_file())
        self.assertFalse(b.exists())
        for output in (a, folder / "sub" / "deep" / "b.jpg"):
            marker, width, height, ok = _first_jpeg_info(output)
            self.assertEqual(marker, 0xC0)
            self.assertEqual((width, height), (280, 400))
            self.assertTrue(ok)
            self.assertLessEqual(output.stat().st_size, 512 * 1024)
        self.assertGreaterEqual(len(progress), 2)
        self.assertEqual(progress[-1][0], "cover")
        self.assertAlmostEqual(progress[-1][1], 1.0)

    def test_cover_skips_when_same_name_jpg_exists(self) -> None:
        folder = self._fresh_out("cover_conflict")
        jpg = self._make_image(folder / "same.jpg", 200, 200)
        png = self._make_image(folder / "same.png", 200, 200)
        original_png = png.read_bytes()
        sources = converter.collect_image_files(folder)
        self.assertEqual(sources, [jpg, png])
        result = converter.convert_cover_images(sources, "music")
        self.assertEqual((result.converted, result.skipped, result.failed), (1, 1, 0))
        self.assertEqual(result.items[1].status, "skipped")
        self.assertTrue(png.exists())
        self.assertEqual(png.read_bytes(), original_png)
        marker, width, height, ok = _first_jpeg_info(jpg)
        self.assertEqual((marker, width, height, ok), (0xC0, 240, 240, True))

    def test_cover_cancel_before_start(self) -> None:
        folder = self._fresh_out("cover_cancel")
        source = self._make_image(folder / "a.jpg", 100, 100)
        event = threading.Event()
        event.set()
        with self.assertRaises(converter.ConversionCancelled):
            converter.convert_cover_file(source, "music", cancel_event=event)
        result = converter.convert_cover_images([source], "music", cancel_event=event)
        self.assertTrue(result.cancelled)
        self.assertEqual(result.converted, 0)
        self.assertEqual(result.items, [])

    # ------------------------------------------------------------ 普通图片
    def _make_solid_image(self, path: Path, width: int, height: int, color: str) -> Path:
        path.parent.mkdir(parents=True, exist_ok=True)
        _run_ffmpeg(
            [
                "-f", "lavfi",
                "-i", "color=c={}:s={}x{}:d=1".format(color, width, height),
                "-frames:v", "1", "-update", "1",
                str(path),
            ]
        )
        return path

    def test_picture_crop_fills_and_fit_pads_black(self) -> None:
        folder = self._fresh_out("picture_modes")
        source = self._make_solid_image(folder / "red_640x360.png", 640, 360, "red")
        original = source.read_bytes()
        out_crop = self._fresh_out("picture_out_crop")
        out_fit = self._fresh_out("picture_out_fit")

        r_crop = converter.convert_picture_file(
            source,
            converter.PictureOptions(crop_mode="crop", direct_replace=False, output_root=out_crop),
        )
        self.assertEqual(r_crop.status, "converted")
        self.assertEqual(r_crop.target, out_crop / "red_640x360.jpg")
        self.assertTrue(source.exists() and source.read_bytes() == original)
        marker, width, height, ok = _first_jpeg_info(r_crop.target)
        self.assertEqual((marker, width, height, ok), (0xC0, 460, 460, True))
        self.assertLessEqual(r_crop.target.stat().st_size, 2 * 1024 * 1024)
        corner = _sample_rgb(r_crop.target, 0, 0)
        self.assertGreater(corner[0], 200)
        self.assertLess(corner[1], 60)
        self.assertLess(corner[2], 60)

        r_fit = converter.convert_picture_file(
            source,
            converter.PictureOptions(crop_mode="fit", direct_replace=False, output_root=out_fit),
        )
        self.assertEqual(r_fit.status, "converted")
        corner = _sample_rgb(r_fit.target, 0, 0)
        self.assertLess(max(corner), 20)
        center = _sample_rgb(r_fit.target, 230, 230)
        self.assertGreater(center[0], 200)
        self.assertLess(center[1], 60)
        self.assertLess(center[2], 60)
        marker, width, height, ok = _first_jpeg_info(r_fit.target)
        self.assertEqual((marker, width, height, ok), (0xC0, 460, 460, True))

    def test_picture_batch_flat_output_and_collision_suffix(self) -> None:
        folder = self._fresh_out("picture_batch")
        a = self._make_solid_image(folder / "dir1" / "same.jpg", 640, 360, "red")
        b = self._make_solid_image(folder / "dir2" / "same.png", 360, 640, "blue")
        txt = folder / "dir2" / "notes.txt"
        txt.write_text("keep", encoding="utf-8")
        out = self._fresh_out("picture_flat_out")
        existing = out / "same.jpg"
        existing.write_bytes(b"keep-me")
        progress: list[tuple[str, float]] = []
        sources = converter.collect_image_files(folder)
        self.assertEqual(sources, [a, b])
        result = converter.convert_picture_images(
            sources,
            converter.PictureOptions(crop_mode="crop", direct_replace=False, output_root=out),
            progress_cb=lambda phase, frac: progress.append((phase, frac)),
        )
        self.assertEqual((result.converted, result.skipped, result.failed), (2, 0, 0))
        self.assertEqual(existing.read_bytes(), b"keep-me")
        self.assertTrue((out / "same_1.jpg").is_file())
        self.assertTrue((out / "same_2.jpg").is_file())
        self.assertTrue(a.is_file() and b.is_file())
        self.assertEqual(txt.read_text(encoding="utf-8"), "keep")
        for name in ("same_1.jpg", "same_2.jpg"):
            marker, width, height, ok = _first_jpeg_info(out / name)
            self.assertEqual((marker, width, height, ok), (0xC0, 460, 460, True))
        self.assertEqual(progress[-1][0], "picture")
        self.assertAlmostEqual(progress[-1][1], 1.0)
        self.assertFalse(any(p.name.startswith(".hmptool_img_") for p in out.iterdir()))

    def test_picture_direct_replace_switch(self) -> None:
        folder = self._fresh_out("picture_replace")
        jpg = self._make_solid_image(folder / "photo.jpg", 640, 360, "red")
        png = self._make_solid_image(folder / "cover.png", 360, 640, "blue")
        old_jpg = jpg.read_bytes()
        options = converter.PictureOptions(crop_mode="crop", direct_replace=True)
        r1 = converter.convert_picture_file(jpg, options)
        r2 = converter.convert_picture_file(png, options)
        self.assertEqual(r1.status, "converted")
        self.assertEqual(r1.target, jpg)
        self.assertNotEqual(jpg.read_bytes(), old_jpg)
        marker, width, height, ok = _first_jpeg_info(jpg)
        self.assertEqual((marker, width, height, ok), (0xC0, 460, 460, True))
        self.assertEqual(r2.status, "converted")
        self.assertEqual(r2.target, folder / "cover.jpg")
        self.assertFalse(png.exists())
        self.assertTrue((folder / "cover.jpg").is_file())
        marker, width, height, ok = _first_jpeg_info(folder / "cover.jpg")
        self.assertEqual((marker, width, height, ok), (0xC0, 460, 460, True))

    # ------------------------------------------------------------ 锁屏动画
    def test_lock_animation_conversion_and_validation(self) -> None:
        out_root = self._fresh_out("lock_out")
        result = converter.convert_lock_animation(
            converter.LockAnimationOptions(self.sample_av, out_root)
        )
        self.assertEqual(result.output_path, out_root / "000.mjpeg")
        self.assertTrue(result.output_path.is_file())
        self.assertFalse((out_root / "000.wav").exists())
        self.assertLessEqual(result.size, 4 * 1024 * 1024)
        self.assertEqual(result.size, result.output_path.stat().st_size)
        self.assertEqual(result.quality, 1)
        self.assertFalse(result.lowered)
        self.assertEqual(result.initial_size, result.size)
        self.assertGreater(result.frames, 0)
        self.assertLessEqual(result.frames, 240)
        self.assertAlmostEqual(result.duration, result.frames / 60.0)
        self.assertAlmostEqual(result.duration, 1.2, delta=0.15)
        self.assertEqual(converter.validate_lock_animation(result.output_path), result.frames)
        marker, width, height, ok = _first_jpeg_info(result.output_path)
        self.assertEqual((marker, width, height, ok), (0xC0, 460, 460, True))
        self.assertFalse(any(p.name.startswith(".hmptool_lock_") for p in out_root.iterdir()))

    def test_lock_animation_three_seconds_produces_180_frames(self) -> None:
        folder = self._fresh_out("lock_3s_src")
        src = folder / "three.mkv"
        _run_ffmpeg(
            [
                "-f", "lavfi", "-i", "color=c=blue:s=64x64:r=30:d=3",
                "-c:v", "mpeg4", "-q:v", "5", "-an", str(src),
            ]
        )
        out_root = self._fresh_out("lock_3s_out")
        result = converter.convert_lock_animation(
            converter.LockAnimationOptions(src, out_root)
        )
        self.assertEqual(result.frames, 180)
        self.assertAlmostEqual(result.duration, 3.0)
        self.assertEqual(converter.validate_lock_animation(result.output_path), 180)

    def test_lock_animation_center_crop_fills(self) -> None:
        folder = self._fresh_out("lock_crop")
        src = folder / "red.mkv"
        _run_ffmpeg(
            [
                "-f", "lavfi", "-i", "color=c=red:s=640x360:r=30:d=0.5",
                "-c:v", "mpeg4", "-q:v", "5", "-an", str(src),
            ]
        )
        out_root = self._fresh_out("lock_crop_out")
        result = converter.convert_lock_animation(
            converter.LockAnimationOptions(src, out_root)
        )
        corner = _sample_rgb(result.output_path, 0, 0)
        self.assertGreater(corner[0], 200)
        self.assertLess(corner[1], 60)
        self.assertLess(corner[2], 60)

    def test_lock_animation_rejects_over_4_seconds(self) -> None:
        folder = self._fresh_out("lock_long")
        src = folder / "long.mkv"
        _run_ffmpeg(
            [
                "-f", "lavfi", "-i", "testsrc2=size=64x64:rate=10:duration=4.5",
                "-c:v", "mpeg4", "-q:v", "8", "-an", str(src),
            ]
        )
        out_root = self._fresh_out("lock_long_out")
        with self.assertRaises(converter.ConversionError) as ctx:
            converter.convert_lock_animation(
                converter.LockAnimationOptions(src, out_root)
            )
        self.assertIn("4 秒", str(ctx.exception))
        self.assertFalse((out_root / "000.mjpeg").exists())
        self.assertFalse(any(p.name.startswith(".hmptool_lock_") for p in out_root.iterdir()))

    def test_lock_animation_auto_lowers_quality_over_4mib(self) -> None:
        base_out = self._fresh_out("lock_auto_base")
        base = converter.convert_lock_animation(
            converter.LockAnimationOptions(self.sample_av, base_out)
        )
        self.assertEqual(base.quality, 1)
        self.assertFalse(base.lowered)
        limit = max(1, int(base.size * 0.8))
        out_root = self._fresh_out("lock_auto_out")
        logs: list[str] = []
        with mock.patch.object(converter, "LOCK_ANIMATION_MAX_BYTES", limit):
            result = converter.convert_lock_animation(
                converter.LockAnimationOptions(self.sample_av, out_root),
                log_cb=logs.append,
            )
            self.assertTrue(result.lowered)
            self.assertGreater(result.quality, 1)
            self.assertEqual(result.initial_size, base.size)
            self.assertGreater(result.initial_size, limit)
            self.assertLessEqual(result.size, limit)
            self.assertTrue(result.output_path.is_file())
            self.assertEqual(converter.validate_lock_animation(result.output_path), result.frames)
        self.assertTrue(any("自动降低质量" in line for line in logs))
        self.assertFalse(any(p.name.startswith(".hmptool_lock_") for p in out_root.iterdir()))

    def test_lock_animation_errors_when_lowest_quality_still_too_large(self) -> None:
        out_root = self._fresh_out("lock_size_out")
        with mock.patch.object(converter, "LOCK_ANIMATION_MAX_BYTES", 100):
            with self.assertRaises(converter.ConversionError) as ctx:
                converter.convert_lock_animation(
                    converter.LockAnimationOptions(self.sample_av, out_root)
                )
        self.assertIn("最低", str(ctx.exception))
        self.assertIn("q:v 31", str(ctx.exception))
        self.assertFalse((out_root / "000.mjpeg").exists())
        self.assertFalse(any(p.name.startswith(".hmptool_lock_") for p in out_root.iterdir()))

    def test_lock_animation_overwrite_behavior(self) -> None:
        out_root = self._fresh_out("lock_overwrite")
        options = converter.LockAnimationOptions(self.sample_av, out_root)
        first = converter.convert_lock_animation(options)
        old = first.output_path.read_bytes()
        with self.assertRaises(converter.OutputExistsError):
            converter.convert_lock_animation(options)
        self.assertEqual(first.output_path.read_bytes(), old)
        options.overwrite = True
        second = converter.convert_lock_animation(options)
        self.assertEqual(second.output_path, first.output_path)
        self.assertTrue(second.output_path.is_file())


if __name__ == "__main__":
    unittest.main()
