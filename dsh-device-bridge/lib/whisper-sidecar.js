import { spawn as nodeSpawn } from 'node:child_process';
import fs from 'node:fs';
import path from 'node:path';
import {
  VoiceInputError,
  isWellFormedString,
} from './voice-errors.js';

export const DEFAULT_WHISPER_DIR = 'F:\\PROJECT\\HEI_MAO_POD_2\\dsh-whisper';
export const DEFAULT_WHISPER_BASE_URL = 'http://127.0.0.1:9000';

const DEFAULT_STARTUP_TIMEOUT_MS = 90_000;
const DEFAULT_HEALTH_TIMEOUT_MS = 2_000;
const DEFAULT_TRANSCRIBE_TIMEOUT_MS = 30_000;
const DEFAULT_STOP_TIMEOUT_MS = 6_000;
const DEFAULT_POLL_INTERVAL_MS = 300;
const TEXT_MAX_BYTES = 1024;

function abortError() {
  const error = new Error('voice operation aborted');
  error.name = 'AbortError';
  return error;
}

function delay(ms, signal) {
  if (signal?.aborted) return Promise.reject(abortError());
  return new Promise((resolve, reject) => {
    const timer = setTimeout(() => {
      signal?.removeEventListener('abort', onAbort);
      resolve();
    }, Math.max(0, ms));
    function onAbort() {
      clearTimeout(timer);
      reject(abortError());
    }
    signal?.addEventListener('abort', onAbort, { once: true });
  });
}

/**
 * Link a caller-provided AbortSignal with a local timeout. The returned
 * controller is aborted on either event; `timedOut` distinguishes the local
 * timeout from caller cancellation.
 */
function timedController(externalSignal, timeoutMs) {
  const controller = new AbortController();
  let timer = null;
  let timedOut = false;
  const onAbort = () => controller.abort(externalSignal?.reason);
  if (externalSignal) {
    if (externalSignal.aborted) onAbort();
    else externalSignal.addEventListener('abort', onAbort, { once: true });
  }
  if (!externalSignal?.aborted && Number.isFinite(timeoutMs) && timeoutMs > 0) {
    timer = setTimeout(() => {
      timedOut = true;
      controller.abort();
    }, timeoutMs);
  }
  return {
    controller,
    get timedOut() { return timedOut; },
    cleanup() {
      if (timer !== null) clearTimeout(timer);
      if (externalSignal) externalSignal.removeEventListener('abort', onAbort);
    },
  };
}

function isLoopbackUrl(raw) {
  try {
    const url = new URL(raw);
    if (url.protocol !== 'http:') return false;
    return url.hostname === '127.0.0.1' || url.hostname === 'localhost' || url.hostname === '[::1]' || url.hostname === '::1';
  } catch {
    return false;
  }
}

/**
 * Lazy lifecycle and HTTP client for the local faster-whisper sidecar.
 *
 * The plugin never launches a Windows service, scheduled task or boot entry.
 * On the first recognition request it checks /health. If no sidecar is
 * running it starts the sidecar through the deployed start-whisper.ps1 script
 * and records ownership so bridge shutdown can stop that instance through
 * stop-whisper.ps1. A sidecar that answered /health before the plugin started
 * is treated as external and is left untouched on shutdown.
 */
export class WhisperSidecar {
  constructor({
    dir = DEFAULT_WHISPER_DIR,
    baseUrl = DEFAULT_WHISPER_BASE_URL,
    log = console,
    fetchImpl = globalThis.fetch,
    spawnImpl = nodeSpawn,
    powershellPath = 'powershell.exe',
    startupTimeoutMs = DEFAULT_STARTUP_TIMEOUT_MS,
    healthTimeoutMs = DEFAULT_HEALTH_TIMEOUT_MS,
    transcribeTimeoutMs = DEFAULT_TRANSCRIBE_TIMEOUT_MS,
    stopTimeoutMs = DEFAULT_STOP_TIMEOUT_MS,
    pollIntervalMs = DEFAULT_POLL_INTERVAL_MS,
  } = {}) {
    if (!isLoopbackUrl(baseUrl)) {
      throw new Error('whisper sidecar URL must be an HTTP loopback address');
    }
    this.dir = path.resolve(dir);
    this.baseUrl = baseUrl.replace(/\/+$/, '');
    this.log = log;
    this.fetchImpl = fetchImpl;
    this.spawnImpl = spawnImpl;
    this.powershellPath = powershellPath;
    this.startupTimeoutMs = startupTimeoutMs;
    this.healthTimeoutMs = healthTimeoutMs;
    this.transcribeTimeoutMs = transcribeTimeoutMs;
    this.stopTimeoutMs = stopTimeoutMs;
    this.pollIntervalMs = pollIntervalMs;

    this.closed = false;
    this.owned = false;
    this.state = 'stopped';
    this.launch = null;
    this.externalLogged = false;
    this.closePromise = null;
  }

  get startScript() {
    return path.join(this.dir, 'start-whisper.ps1');
  }

  get stopScript() {
    return path.join(this.dir, 'stop-whisper.ps1');
  }

  async checkHealth({ signal } = {}) {
    if (typeof this.fetchImpl !== 'function') return false;
    const timeout = timedController(signal, this.healthTimeoutMs);
    try {
      const response = await this.fetchImpl(`${this.baseUrl}/health`, {
        method: 'GET',
        headers: { accept: 'application/json' },
        signal: timeout.controller.signal,
      });
      if (!response || response.ok !== true) return false;
      const payload = await response.json();
      return payload?.status === 'ok';
    } catch {
      return false;
    } finally {
      timeout.cleanup();
    }
  }

  spawnScript(scriptPath, extraArgs = []) {
    if (typeof this.spawnImpl !== 'function') throw new Error('spawn is unavailable');
    if (!fs.existsSync(scriptPath)) throw new Error(`missing sidecar script: ${scriptPath}`);
    return this.spawnImpl(this.powershellPath, [
      '-NoProfile',
      '-NonInteractive',
      '-ExecutionPolicy',
      'Bypass',
      '-File',
      scriptPath,
      ...extraArgs,
    ], {
      cwd: this.dir,
      windowsHide: true,
      stdio: 'ignore',
    });
  }

  startLaunch() {
    const waitSeconds = Math.max(1, Math.ceil(this.startupTimeoutMs / 1000));
    let child;
    try {
      child = this.spawnScript(this.startScript, ['-WaitSeconds', String(waitSeconds)]);
    } catch (error) {
      this.state = 'failed';
      this.log.warn?.(`voice sidecar start failed: ${String(error?.message ?? error)}`);
      throw new VoiceInputError('asr_unavailable', { cause: error });
    }
    const launch = {
      child,
      exited: false,
      exitCode: null,
      failed: false,
      startedAt: Date.now(),
    };
    child.on?.('error', (error) => {
      launch.failed = true;
      launch.error = error;
      this.log.warn?.(`voice sidecar start process error: ${String(error?.message ?? error)}`);
    });
    child.on?.('exit', (code) => {
      launch.exited = true;
      launch.exitCode = code;
    });
    this.owned = true;
    this.launch = launch;
    this.state = 'starting';
    this.log.info?.(`voice sidecar cold start via ${path.basename(this.startScript)}`);
    return launch;
  }

  /**
   * Wait until /health reports ok, starting the sidecar exactly once if it was
   * not already running. Device voice timeouts are shorter than the script's
   * own 90-second startup wait; a timed-out caller can abort while the sidecar
   * continues warming for a later request.
   */
  async ensureReady({ signal, timeoutMs = this.startupTimeoutMs } = {}) {
    if (this.closed) throw new VoiceInputError('asr_unavailable');
    if (signal?.aborted) throw abortError();

    if (await this.checkHealth({ signal })) {
      if (this.closed) throw new VoiceInputError('asr_unavailable');
      if (!this.owned && !this.externalLogged) {
        this.externalLogged = true;
        this.log.info?.('voice sidecar already running; leaving it untouched on shutdown');
      }
      this.state = 'running';
      return;
    }
    // A caller may have timed out or cancelled while the health probe was in
    // flight; do not cold-start a sidecar for a request that no longer exists.
    if (this.closed) throw new VoiceInputError('asr_unavailable');
    if (signal?.aborted) throw abortError();

    // The startup helper exits once health is ready; that same launch entry is
    // stale if the sidecar has since died. Drop it so this request can start a
    // fresh instance instead of failing once before retrying.
    if (this.launch?.exited || this.launch?.failed) this.launch = null;
    if (!this.launch) this.startLaunch();

    const deadline = Date.now() + Math.max(0, timeoutMs);
    for (;;) {
      if (this.closed) throw new VoiceInputError('asr_unavailable');
      if (signal?.aborted) throw abortError();

      if (await this.checkHealth({ signal })) {
        this.state = 'running';
        const elapsed = Date.now() - (this.launch?.startedAt ?? Date.now());
        this.log.info?.(`voice sidecar ready in ${elapsed}ms`);
        return;
      }

      const launch = this.launch;
      if (launch?.failed || (launch?.exited && launch.exitCode !== 0)) {
        const cause = launch.error ?? new Error(`start script exited with code ${String(launch.exitCode ?? 'unknown')}`);
        this.launch = null;
        this.log.warn?.(`voice sidecar failed to start: ${String(cause?.message ?? cause)}`);
        throw new VoiceInputError('asr_unavailable', { cause });
      }
      if (launch?.exited && launch.exitCode === 0) {
        // The deployed start script only exits 0 after /health became ok; if
        // health is no longer reachable the process died immediately after.
        const cause = new Error('start script exited before the sidecar became healthy');
        this.launch = null;
        this.log.warn?.(`voice sidecar failed to start: ${cause.message}`);
        throw new VoiceInputError('asr_unavailable', { cause });
      }

      if (Date.now() >= deadline) {
        throw new VoiceInputError('asr_timeout');
      }
      await delay(Math.min(this.pollIntervalMs, Math.max(0, deadline - Date.now())), signal);
    }
  }

  /**
   * POST one WAV buffer to the local sidecar. Only the local loopback endpoint
   * is ever used; no audio or recognized text is sent to an external service.
   */
  async transcribe(wavBuffer, { signal } = {}) {
    if (this.closed) throw new VoiceInputError('asr_unavailable');
    if (typeof FormData !== 'function' || typeof Blob !== 'function') {
      throw new VoiceInputError('asr_unavailable');
    }
    await this.ensureReady({ signal });
    if (this.closed) throw new VoiceInputError('asr_unavailable');
    if (signal?.aborted) throw abortError();

    const form = new FormData();
    form.append('file', new Blob([wavBuffer], { type: 'audio/wav' }), 'voice.wav');
    form.append('language', 'zh');
    form.append('response_format', 'json');

    const timeout = timedController(signal, this.transcribeTimeoutMs);
    const startedAt = Date.now();
    let response;
    try {
      response = await this.fetchImpl(`${this.baseUrl}/v1/audio/transcriptions`, {
        method: 'POST',
        body: form,
        signal: timeout.controller.signal,
      });
    } catch (error) {
      if (timeout.timedOut) throw new VoiceInputError('asr_timeout', { cause: error });
      if (signal?.aborted) throw abortError();
      throw new VoiceInputError('asr_unavailable', { cause: error });
    } finally {
      timeout.cleanup();
    }

    if (!response || response.ok !== true) {
      this.log.warn?.(`voice sidecar transcription failed (HTTP ${String(response?.status ?? 'unknown')})`);
      throw new VoiceInputError('asr_failed');
    }

    let payload;
    try {
      payload = await response.json();
    } catch (error) {
      throw new VoiceInputError('asr_failed', { cause: error });
    }
    if (typeof payload?.text !== 'string' || !isWellFormedString(payload.text)) {
      throw new VoiceInputError('asr_failed');
    }
    const text = payload.text.trim();
    if (text.length === 0) throw new VoiceInputError('empty_text');
    if (Buffer.byteLength(text, 'utf8') > TEXT_MAX_BYTES) throw new VoiceInputError('text_too_long');

    const elapsed = Date.now() - startedAt;
    this.log.info?.(`voice sidecar transcribed ${wavBuffer.length} bytes in ${elapsed}ms`);
    return text;
  }

  waitForChild(child, timeoutMs) {
    return new Promise((resolve) => {
      let settled = false;
      const finish = () => {
        if (settled) return;
        settled = true;
        clearTimeout(timer);
        resolve();
      };
      const timer = setTimeout(finish, Math.max(1, timeoutMs));
      child.once?.('exit', finish);
      child.once?.('error', finish);
    });
  }

  /**
   * Stop only a sidecar instance started by this manager. A pre-existing
   * /health-ok instance is external and is intentionally not stopped.
   */
  close() {
    if (this.closePromise) return this.closePromise;
    this.closePromise = (async () => {
      const wasOwned = this.owned;
      this.closed = true;
      if (!wasOwned) {
        this.state = 'stopped';
        return;
      }
      this.state = 'stopping';
      try {
        // End the PowerShell startup wrapper first so it cannot launch the
        // Python server after the stop script has already scanned processes.
        try { this.launch?.child?.kill?.(); } catch { /* ignore */ }
        if (fs.existsSync(this.stopScript)) {
          const stopChild = this.spawnScript(this.stopScript);
          await this.waitForChild(stopChild, this.stopTimeoutMs);
        } else {
          this.log.warn?.(`voice sidecar stop script is missing: ${this.stopScript}`);
        }
      } catch (error) {
        this.log.warn?.(`voice sidecar stop failed: ${String(error?.message ?? error)}`);
      } finally {
        try { this.launch?.child?.kill?.(); } catch { /* ignore */ }
        this.launch = null;
        this.owned = false;
        this.state = 'stopped';
      }
    })();
    return this.closePromise;
  }
}
