"""Local faster-whisper HTTP sidecar for DSH device voice input.

The server listens on 127.0.0.1 only and exposes:
  GET  /health
  POST /v1/audio/transcriptions   (multipart form: file, optional language/response_format/prompt)

It is intentionally dependency-light at the HTTP layer (FastAPI + uvicorn).
The Whisper model is loaded once when the process starts and kept resident.
"""

from __future__ import annotations

import io
import logging
import os
import sys
import threading
import time
from pathlib import Path
from typing import Optional

BASE_DIR = Path(__file__).resolve().parent
LOG_PATH = Path(os.environ.get("WHISPER_LOG", BASE_DIR / "logs" / "whisper-server.log"))
LOG_PATH.parent.mkdir(parents=True, exist_ok=True)


def _add_cuda_dll_dirs() -> None:
    """Make pip-installed NVIDIA DLL folders discoverable before importing ct2."""
    site_packages = Path(sys.prefix) / "Lib" / "site-packages"
    candidates = [
        site_packages / "nvidia" / "cublas" / "bin",
        site_packages / "nvidia" / "cudnn" / "bin",
        BASE_DIR / "cuda" / "bin",
    ]
    for directory in candidates:
        if not directory.is_dir():
            continue
        # PATH helps DLL loading performed inside ctranslate2/ct2 native code.
        os.environ["PATH"] = str(directory) + os.pathsep + os.environ.get("PATH", "")
        if hasattr(os, "add_dll_directory"):
            try:
                os.add_dll_directory(str(directory))
            except OSError:
                pass


_add_cuda_dll_dirs()

import uvicorn  # noqa: E402
from fastapi import FastAPI, File, Form, HTTPException, UploadFile  # noqa: E402
from fastapi.responses import PlainTextResponse  # noqa: E402
from faster_whisper import WhisperModel  # noqa: E402

handlers: list[logging.Handler] = [
    logging.FileHandler(LOG_PATH, encoding="utf-8"),
]
if sys.stderr is not None:
    handlers.append(logging.StreamHandler())
logging.basicConfig(
    level=logging.INFO,
    format="%(asctime)s %(levelname)s %(message)s",
    handlers=handlers,
)
LOG = logging.getLogger("whisper-sidecar")

DEFAULT_LOCAL_MODEL = BASE_DIR / "models" / "faster-whisper-large-v3-turbo"
MODEL_NAME = os.environ.get("WHISPER_MODEL", "").strip()
if not MODEL_NAME:
    MODEL_NAME = str(DEFAULT_LOCAL_MODEL) if DEFAULT_LOCAL_MODEL.is_dir() else "large-v3-turbo"
DEVICE = os.environ.get("WHISPER_DEVICE", "cuda").strip().lower()
COMPUTE_TYPE = os.environ.get(
    "WHISPER_COMPUTE_TYPE", "float16" if DEVICE == "cuda" else "int8"
)
LANGUAGE = os.environ.get("WHISPER_LANGUAGE", "zh").strip().lower()
BEAM_SIZE = int(os.environ.get("WHISPER_BEAM_SIZE", "5"))
# Silero VAD filters silence/noise-only recordings before decoding, avoiding
# Whisper's memorized subtitle hallucinations on empty microphone input.
VAD_FILTER = os.environ.get("WHISPER_VAD_FILTER", "1").strip() == "1"
# Default prompt biases segmented Chinese output toward Simplified Chinese and
# punctuation, matching the project's Chinese voice-input usage. Set
# WHISPER_PROMPT=off to disable it for A/B testing, or set a custom prompt.
DEFAULT_INITIAL_PROMPT = (
    "以下是简体中文普通话的语音转写，请使用简体中文，并正确添加逗号、句号等标点符号。"
)
_prompt_env = os.environ.get("WHISPER_PROMPT")
if _prompt_env is None:
    INITIAL_PROMPT = DEFAULT_INITIAL_PROMPT
else:
    _prompt_value = _prompt_env.strip()
    INITIAL_PROMPT = (
        None if _prompt_value.lower() in ("", "none", "off", "0") else _prompt_value
    )
CPU_THREADS = int(os.environ.get("WHISPER_CPU_THREADS", "8"))
MAX_UPLOAD_MB = int(os.environ.get("WHISPER_MAX_UPLOAD_MB", "25"))
HOST = os.environ.get("WHISPER_HOST", "127.0.0.1")
PORT = int(os.environ.get("WHISPER_PORT", "9000"))

PID_PATH = os.environ.get("WHISPER_PID_FILE", "").strip()
if PID_PATH:
    try:
        pid_file = Path(PID_PATH)
        pid_file.parent.mkdir(parents=True, exist_ok=True)
        pid_file.write_text(str(os.getpid()), encoding="ascii")
    except OSError:
        LOG.warning("Unable to write PID file: %s", PID_PATH)

LOG.info(
    "Loading model=%s device=%s compute_type=%s language=%s vad_filter=%s prompt=%r",
    MODEL_NAME,
    DEVICE,
    COMPUTE_TYPE,
    LANGUAGE or "auto",
    VAD_FILTER,
    INITIAL_PROMPT,
)
load_kwargs = {}
if DEVICE == "cpu":
    load_kwargs["cpu_threads"] = CPU_THREADS
try:
    whisper_model = WhisperModel(
        MODEL_NAME, device=DEVICE, compute_type=COMPUTE_TYPE, **load_kwargs
    )
except Exception:
    LOG.exception("Failed to load Whisper model")
    raise
LOG.info("Whisper model loaded")


def _warmup_model() -> None:
    """Run one silent inference to compile/load CUDA kernels before serving."""
    if os.environ.get("WHISPER_WARMUP", "1").strip() == "0":
        return
    import wave

    started = time.perf_counter()
    try:
        buf = io.BytesIO()
        with wave.open(buf, "wb") as wav:
            wav.setnchannels(1)
            wav.setsampwidth(2)
            wav.setframerate(16000)
            wav.writeframes(b"\x00\x00" * 16000)  # 1 second of silence
        warm_lang = LANGUAGE if LANGUAGE not in ("", "auto", "none") else "zh"
        with _transcribe_lock:
            segments, _ = whisper_model.transcribe(
                io.BytesIO(buf.getvalue()),
                language=warm_lang,
                beam_size=BEAM_SIZE,
                vad_filter=False,
                condition_on_previous_text=False,
            )
            list(segments)
        LOG.info("Warmup completed in %.2fs", time.perf_counter() - started)
    except Exception:
        LOG.exception("Warmup failed; continuing without warmup")


# _transcribe_lock must exist before warmup runs
app = FastAPI(title="DSH Whisper Sidecar")
_transcribe_lock = threading.Lock()
_warmup_model()


@app.get("/health")
def health():
    return {
        "status": "ok",
        "model": MODEL_NAME,
        "device": DEVICE,
        "compute_type": COMPUTE_TYPE,
        "language": LANGUAGE or "auto",
        "vad_filter": VAD_FILTER,
        "initial_prompt": INITIAL_PROMPT,
    }


@app.post("/v1/audio/transcriptions")
def transcribe(
    file: UploadFile = File(...),
    language: Optional[str] = Form(None),
    model: Optional[str] = Form(None),  # OpenAI-compatible field, ignored here
    response_format: Optional[str] = Form("json"),
    prompt: Optional[str] = Form(None),
):
    max_bytes = MAX_UPLOAD_MB * 1024 * 1024
    data = file.file.read(max_bytes + 1)
    if not data:
        raise HTTPException(status_code=400, detail="empty audio file")
    if len(data) > max_bytes:
        raise HTTPException(status_code=413, detail="audio file too large")

    lang = (language or LANGUAGE or "").strip().lower()
    if lang in ("", "auto", "none"):
        lang = None
    initial_prompt = (prompt or "").strip() or INITIAL_PROMPT

    started = time.perf_counter()
    try:
        with _transcribe_lock:
            segments, info = whisper_model.transcribe(
                io.BytesIO(data),
                language=lang,
                beam_size=BEAM_SIZE,
                vad_filter=VAD_FILTER,
                initial_prompt=initial_prompt,
                condition_on_previous_text=False,
            )
            text = "".join(segment.text for segment in segments).strip()
    except Exception as exc:
        LOG.exception("Transcription failed")
        raise HTTPException(status_code=500, detail=str(exc)) from exc

    elapsed = time.perf_counter() - started
    duration = getattr(info, "duration", 0.0) or 0.0
    after_vad = getattr(info, "duration_after_vad", None)
    if after_vad is None:
        after_vad = duration
    LOG.info(
        "Transcribed %.2fs audio (VAD kept %.2fs) in %.2fs: %r",
        duration,
        after_vad,
        elapsed,
        text,
    )

    if (response_format or "json").strip().lower() == "text":
        return PlainTextResponse(text)
    return {"text": text}


if __name__ == "__main__":
    uvicorn.run(app, host=HOST, port=PORT, log_level="warning")
