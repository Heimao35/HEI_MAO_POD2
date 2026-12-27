import { PROTOCOL_VERSION } from './frames.js';
import {
  VOICE_INPUT_FEATURE,
  VOICE_ERROR_MESSAGES,
  VoiceInputError,
  isWellFormedString,
  voiceErrorMessage,
} from './voice-errors.js';

export { VOICE_INPUT_FEATURE };

export const VOICE_MAX_CHUNKS = 45;
export const VOICE_MAX_CHUNK_BYTES = 5376;
export const VOICE_WAV_HEADER_BYTES = 44;
export const VOICE_MAX_AUDIO_BYTES = 16_000 * 15;
export const VOICE_MAX_WAV_BYTES = VOICE_WAV_HEADER_BYTES + VOICE_MAX_AUDIO_BYTES;
export const VOICE_TEXT_MAX_BYTES = 1024;
export const VOICE_UPLOAD_IDLE_MS = 8_000;
export const VOICE_TRANSCRIPTION_TIMEOUT_MS = 27_000;

const VOICE_ID_RE = /^voice-\d+$/;
const PROMPT_ID_RE = /^prompt-\d+$/;
const ID_MAX_LENGTH = 64;
const BASE64_RE = /^(?:[A-Za-z0-9+/]{4})*(?:[A-Za-z0-9+/]{2}==|[A-Za-z0-9+/]{3}=)?$/;
const MAX_CHUNK_BASE64_LENGTH = Math.ceil(VOICE_MAX_CHUNK_BYTES / 3) * 4;

function isIntegerInRange(value, min, max) {
  return Number.isSafeInteger(value) && value >= min && value <= max;
}

export function isValidVoiceId(value) {
  return typeof value === 'string' && value.length <= ID_MAX_LENGTH && VOICE_ID_RE.test(value);
}

export function isValidPromptId(value) {
  return typeof value === 'string' && value.length <= ID_MAX_LENGTH && PROMPT_ID_RE.test(value);
}

function isNonNegativeFinite(value) {
  return typeof value === 'number' && Number.isFinite(value) && value >= 0;
}

/** Validate the fixed audio format from voice_begin. */
export function validateVoiceBegin(message) {
  if (!message || typeof message !== 'object') return 'invalid_begin';
  if (message.format !== 'wav_mulaw') return 'invalid_format';
  if (message.sampleRate !== 16_000) return 'invalid_sample_rate';
  if (message.channels !== 1) return 'invalid_channels';
  if (message.bits !== 8) return 'invalid_bits';
  if (!isIntegerInRange(message.bytes, VOICE_WAV_HEADER_BYTES + 1, VOICE_MAX_WAV_BYTES)) {
    return 'invalid_bytes';
  }
  if (!isIntegerInRange(message.chunks, 1, VOICE_MAX_CHUNKS)) return 'invalid_chunks';
  // voice chunks carry the complete WAV, including its 44-byte header.
  if (message.bytes > message.chunks * VOICE_MAX_CHUNK_BYTES) return 'invalid_chunk_capacity';
  return null;
}

function decodeVoiceChunk(data) {
  if (typeof data !== 'string' || data.length > MAX_CHUNK_BASE64_LENGTH) return null;
  if (!BASE64_RE.test(data)) return null;
  let raw;
  try {
    raw = Buffer.from(data, 'base64');
  } catch {
    return null;
  }
  if (raw.length > VOICE_MAX_CHUNK_BYTES) return null;
  // Require the standard, canonical padded representation described by the
  // protocol; Buffer.from alone accepts several non-canonical variations.
  if (raw.toString('base64') !== data) return null;
  return raw;
}

/** Standard 44-byte 8-bit mono 16 kHz G.711 mu-law WAV header check. */
export function isValidMulawWav(buffer) {
  if (!Buffer.isBuffer(buffer) || buffer.length < VOICE_WAV_HEADER_BYTES) return false;
  if (buffer.toString('ascii', 0, 4) !== 'RIFF') return false;
  if (buffer.toString('ascii', 8, 12) !== 'WAVE') return false;
  if (buffer.toString('ascii', 12, 16) !== 'fmt ') return false;
  if (buffer.readUInt32LE(4) !== buffer.length - 8) return false;
  if (buffer.readUInt32LE(16) !== 16) return false;
  if (buffer.readUInt16LE(20) !== 7) return false; // WAVE_FORMAT_MULAW
  if (buffer.readUInt16LE(22) !== 1) return false;
  if (buffer.readUInt32LE(24) !== 16_000) return false;
  if (buffer.readUInt32LE(28) !== 16_000) return false;
  if (buffer.readUInt16LE(32) !== 1) return false;
  if (buffer.readUInt16LE(34) !== 8) return false;
  if (buffer.toString('ascii', 36, 40) !== 'data') return false;
  if (buffer.readUInt32LE(40) !== buffer.length - VOICE_WAV_HEADER_BYTES) return false;
  return true;
}

function normalizeRecognizedText(value) {
  if (typeof value !== 'string' || !isWellFormedString(value)) {
    throw new VoiceInputError('asr_failed');
  }
  const text = value.trim();
  if (text.length === 0) throw new VoiceInputError('empty_text');
  if (Buffer.byteLength(text, 'utf8') > VOICE_TEXT_MAX_BYTES) throw new VoiceInputError('text_too_long');
  return text;
}

function voiceSuccess(id, text) {
  return {
    v: PROTOCOL_VERSION,
    type: 'voice_result',
    id,
    ok: true,
    text,
  };
}

function voiceFailure(id, code) {
  return {
    v: PROTOCOL_VERSION,
    type: 'voice_result',
    id,
    ok: false,
    code,
    message: voiceErrorMessage(code),
  };
}

function errorCode(error) {
  if (error instanceof VoiceInputError) return error.code;
  if (error && typeof error.code === 'string' && Object.hasOwn(VOICE_ERROR_MESSAGES, error.code)) return error.code;
  if (error?.name === 'AbortError') return 'asr_timeout';
  return 'asr_failed';
}

/**
 * Per-connection voice upload assembly and asynchronous sidecar submission.
 *
 * No audio or recognized text is logged. The only outputs are the normal
 * voice_result frames on the active authenticated connection.
 */
export class VoiceInputManager {
  constructor({
    transcribe,
    sendResult,
    log = console,
    idleTimeoutMs = VOICE_UPLOAD_IDLE_MS,
    transcriptionTimeoutMs = VOICE_TRANSCRIPTION_TIMEOUT_MS,
  } = {}) {
    if (typeof transcribe !== 'function') throw new TypeError('transcribe is required');
    if (typeof sendResult !== 'function') throw new TypeError('sendResult is required');
    this.transcribe = transcribe;
    this.sendResult = sendResult;
    this.log = log;
    this.idleTimeoutMs = idleTimeoutMs;
    this.transcriptionTimeoutMs = transcriptionTimeoutMs;
    this.clients = new Map();
    this.closed = false;
  }

  clientState(client) {
    let state = this.clients.get(client);
    if (!state) {
      state = { uploads: new Map(), jobs: new Map() };
      this.clients.set(client, state);
    }
    return state;
  }

  clearUpload(upload) {
    if (!upload) return;
    if (upload.timer !== null) {
      clearTimeout(upload.timer);
      upload.timer = null;
    }
  }

  cancelJob(job) {
    if (!job) return;
    job.canceled = true;
    job.done = true;
    if (job.timer !== null) {
      clearTimeout(job.timer);
      job.timer = null;
    }
    try { job.controller?.abort(); } catch { /* ignore */ }
  }

  clearClientActivity(state) {
    if (!state) return;
    for (const upload of state.uploads.values()) this.clearUpload(upload);
    state.uploads.clear();
    for (const job of state.jobs.values()) this.cancelJob(job);
    state.jobs.clear();
  }

  armUploadTimer(state, upload) {
    this.clearUpload(upload);
    upload.timer = setTimeout(() => {
      upload.timer = null;
      if (this.closed) return;
      if (state.uploads.get(upload.id) !== upload) return;
      state.uploads.delete(upload.id);
      this.log.warn?.(`voice upload ${upload.id} timed out before voice_end`);
    }, this.idleTimeoutMs);
  }

  deliver(client, message) {
    try {
      const result = this.sendResult(client, message);
      if (result && typeof result.then === 'function') {
        result.catch((error) => {
          this.log.warn?.(`voice result delivery failed: ${String(error?.message ?? error)}`);
        });
      }
    } catch (error) {
      this.log.warn?.(`voice result delivery failed: ${String(error?.message ?? error)}`);
    }
  }

  invalid(client, id, reason) {
    this.log.warn?.(`voice input rejected (${reason})`);
    this.deliver(client, voiceFailure(id, 'invalid_audio'));
  }

  begin(client, message) {
    if (this.closed || !message || !isValidVoiceId(message.id)) return;
    const state = this.clientState(client);
    // A new recording supersedes any incomplete upload and any result still
    // in flight on the same connection.
    this.clearClientActivity(state);

    const invalidReason = validateVoiceBegin(message);
    const upload = {
      id: message.id,
      invalidReason,
      bytes: Number.isSafeInteger(message.bytes) ? message.bytes : null,
      chunks: Number.isSafeInteger(message.chunks) ? message.chunks : null,
      durationMs: isNonNegativeFinite(message.durationMs) ? message.durationMs : null,
      nextSeq: 0,
      receivedBytes: 0,
      parts: [],
      timer: null,
    };
    state.uploads.set(upload.id, upload);
    this.armUploadTimer(state, upload);
    if (invalidReason) {
      this.log.warn?.(`voice begin rejected (${invalidReason})`);
    } else {
      this.log.info?.(
        `voice upload started id=${upload.id} bytes=${upload.bytes} chunks=${upload.chunks}`
          + (upload.durationMs === null ? '' : ` durationMs=${Math.round(upload.durationMs)}`),
      );
    }
  }

  chunk(client, message) {
    if (this.closed || !message || !isValidVoiceId(message.id)) return;
    const state = this.clients.get(client);
    const upload = state?.uploads.get(message.id);
    if (!upload) return;
    this.armUploadTimer(state, upload);
    if (upload.invalidReason) return;

    if (!Number.isSafeInteger(message.seq) || message.seq !== upload.nextSeq
      || message.seq < 0 || message.seq >= upload.chunks) {
      upload.invalidReason = 'invalid_seq';
      return;
    }
    const raw = decodeVoiceChunk(message.data);
    if (!raw) {
      upload.invalidReason = 'invalid_chunk';
      return;
    }
    if (upload.receivedBytes + raw.length > upload.bytes) {
      upload.invalidReason = 'chunk_bytes_exceed_begin';
      return;
    }
    upload.parts[upload.nextSeq] = raw;
    upload.nextSeq += 1;
    upload.receivedBytes += raw.length;
  }

  end(client, message) {
    if (this.closed || !message || !isValidVoiceId(message.id)) return;
    const state = this.clientState(client);
    const id = message.id;
    const upload = state.uploads.get(id);
    if (!upload) {
      if (state.jobs.has(id)) return;
      this.invalid(client, id, 'missing_upload');
      return;
    }
    this.clearUpload(upload);
    state.uploads.delete(id);

    if (upload.invalidReason) {
      this.invalid(client, id, upload.invalidReason);
      return;
    }
    if (message.chunks !== upload.chunks || message.bytes !== upload.bytes) {
      this.invalid(client, id, 'end_meta_mismatch');
      return;
    }
    if (upload.nextSeq !== upload.chunks || upload.parts.length !== upload.chunks
      || upload.receivedBytes !== upload.bytes) {
      this.invalid(client, id, 'missing_or_extra_chunks');
      return;
    }

    const wav = Buffer.concat(upload.parts);
    if (wav.length !== upload.bytes || !isValidMulawWav(wav)) {
      this.invalid(client, id, 'invalid_wav');
      return;
    }

    const job = {
      id,
      controller: new AbortController(),
      canceled: false,
      done: false,
      timer: null,
      startedAt: Date.now(),
    };
    state.jobs.set(id, job);
    const finish = (payload) => {
      if (job.done) return;
      job.done = true;
      if (job.timer !== null) {
        clearTimeout(job.timer);
        job.timer = null;
      }
      if (state.jobs.get(id) === job) state.jobs.delete(id);
      if (!job.canceled) this.deliver(client, payload);
    };
    job.timer = setTimeout(() => {
      if (job.done || job.canceled) return;
      finish(voiceFailure(id, 'asr_timeout'));
      try { job.controller.abort(); } catch { /* ignore */ }
    }, this.transcriptionTimeoutMs);
    this.log.info?.(`voice transcription queued id=${id} bytes=${wav.length}`);

    Promise.resolve()
      .then(() => this.transcribe(wav, {
        id,
        audioBytes: upload.receivedBytes - VOICE_WAV_HEADER_BYTES,
        durationMs: upload.durationMs,
        signal: job.controller.signal,
      }))
      .then((value) => {
        if (job.done || job.canceled) return;
        try {
          const text = normalizeRecognizedText(value);
          const elapsed = Date.now() - job.startedAt;
          this.log.info?.(`voice transcription ok id=${id} chars=${text.length} elapsedMs=${elapsed}`);
          finish(voiceSuccess(id, text));
        } catch (error) {
          const code = errorCode(error);
          this.log.warn?.(`voice transcription rejected id=${id} code=${code}`);
          finish(voiceFailure(id, code));
        }
      }, (error) => {
        if (job.done || job.canceled) return;
        const code = errorCode(error);
        this.log.warn?.(`voice transcription failed id=${id} code=${code}`);
        finish(voiceFailure(id, code));
      });
  }

  /** Discard all voice work for one client; must not send any late result. */
  dropClient(client) {
    const state = this.clients.get(client);
    if (!state) return;
    this.clearClientActivity(state);
    this.clients.delete(client);
  }

  close() {
    this.closed = true;
    for (const client of [...this.clients.keys()]) this.dropClient(client);
  }
}
