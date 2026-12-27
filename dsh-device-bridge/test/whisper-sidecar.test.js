import test from 'node:test';
import assert from 'node:assert/strict';
import { EventEmitter } from 'node:events';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { WhisperSidecar } from '../lib/whisper-sidecar.js';
import { VoiceInputError } from '../lib/voice-errors.js';

function makeSidecarDir() {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'dsh-device-bridge-whisper-'));
  fs.writeFileSync(path.join(dir, 'start-whisper.ps1'), '# test start script\n');
  fs.writeFileSync(path.join(dir, 'stop-whisper.ps1'), '# test stop script\n');
  return dir;
}

function jsonResponse(body, status = 200) {
  return new Response(JSON.stringify(body), {
    status,
    headers: { 'content-type': 'application/json' },
  });
}

function fakeChild() {
  const child = new EventEmitter();
  child.killed = false;
  child.kill = () => { child.killed = true; };
  return child;
}

async function withSidecarDir(fn) {
  const dir = makeSidecarDir();
  try {
    return await fn(dir);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
}

test('the local sidecar endpoint returns trimmed Chinese text and sends the required multipart fields', async () => {
  await withSidecarDir(async (dir) => {
    const calls = [];
    const fetchImpl = async (url, options = {}) => {
      calls.push({ url, options });
      if (url === 'http://127.0.0.1:9000/health') {
        return jsonResponse({ status: 'ok' });
      }
      if (url === 'http://127.0.0.1:9000/v1/audio/transcriptions') {
        const file = options.body.get('file');
        assert.equal(options.body.get('language'), 'zh');
        assert.equal(options.body.get('response_format'), 'json');
        assert.equal(file.name, 'voice.wav');
        assert.equal(file.type, 'audio/wav');
        const bytes = Buffer.from(await file.arrayBuffer());
        assert.equal(bytes.toString('hex'), '00ff10');
        return jsonResponse({ text: '  你好，世界  ' });
      }
      throw new Error(`unexpected URL ${url}`);
    };
    const spawnCalls = [];
    const sidecar = new WhisperSidecar({
      dir,
      fetchImpl,
      spawnImpl: (...args) => { spawnCalls.push(args); throw new Error('must not start'); },
      log: { info() {}, warn() {} },
    });
    assert.equal(await sidecar.transcribe(Buffer.from([0x00, 0xff, 0x10])), '你好，世界');
    assert.equal(calls.length, 2);
    assert.match(calls[0].url, /^http:\/\/127\.0\.0\.1:9000\/health$/);
    assert.match(calls[1].url, /^http:\/\/127\.0\.0\.1:9000\/v1\/audio\/transcriptions$/);
    assert.equal(calls[1].options.method, 'POST');
    assert.equal(spawnCalls.length, 0, 'an already healthy sidecar is external and must not be started or stopped');
    await sidecar.close();
    assert.equal(spawnCalls.length, 0);
  });
});

test('empty, oversized, malformed and HTTP-failed sidecar responses map to explicit errors', async () => {
  await withSidecarDir(async (dir) => {
    const make = (text, status = 200) => new WhisperSidecar({
      dir,
      fetchImpl: async (url) => {
        if (url.endsWith('/health')) return jsonResponse({ status: 'ok' });
        return jsonResponse({ text }, status);
      },
      spawnImpl: () => { throw new Error('must not start'); },
      log: { info() {}, warn() {} },
    });

    await assert.rejects(
      make('').transcribe(Buffer.from([1])),
      (error) => error instanceof VoiceInputError && error.code === 'empty_text',
    );
    await assert.rejects(
      make('a'.repeat(1025)).transcribe(Buffer.from([1])),
      (error) => error instanceof VoiceInputError && error.code === 'text_too_long',
    );
    await assert.rejects(
      make('', 500).transcribe(Buffer.from([1])),
      (error) => error instanceof VoiceInputError && error.code === 'asr_failed',
    );
    await assert.rejects(
      make('\ud800').transcribe(Buffer.from([1])),
      (error) => error instanceof VoiceInputError && error.code === 'asr_failed',
    );
  });
});

test('an unresponsive sidecar transcription times out with asr_timeout', async () => {
  await withSidecarDir(async (dir) => {
    const sidecar = new WhisperSidecar({
      dir,
      transcribeTimeoutMs: 25,
      fetchImpl: async (url, options = {}) => {
        if (url.endsWith('/health')) return jsonResponse({ status: 'ok' });
        return new Promise((resolve, reject) => {
          const fail = () => reject(new DOMException('aborted', 'AbortError'));
          if (options.signal?.aborted) fail();
          else options.signal?.addEventListener('abort', fail, { once: true });
        });
      },
      spawnImpl: () => { throw new Error('must not start'); },
      log: { info() {}, warn() {} },
    });
    await assert.rejects(
      sidecar.transcribe(Buffer.from([1])),
      (error) => error instanceof VoiceInputError && error.code === 'asr_timeout',
    );
  });
});

test('lazy start, ownership and shutdown use the deployed PowerShell scripts', async () => {
  await withSidecarDir(async (dir) => {
    let healthy = false;
    let startCount = 0;
    let stopCount = 0;
    const spawnCalls = [];
    const spawnImpl = (command, args) => {
      spawnCalls.push({ command, args });
      const child = fakeChild();
      if (args.includes(path.join(dir, 'start-whisper.ps1'))) {
        startCount += 1;
        setTimeout(() => { healthy = true; }, 5);
        child.on('exit', () => {});
      } else if (args.includes(path.join(dir, 'stop-whisper.ps1'))) {
        stopCount += 1;
        setTimeout(() => child.emit('exit', 0), 5);
      } else {
        throw new Error(`unexpected script ${args.join(' ')}`);
      }
      return child;
    };
    const fetchImpl = async (url) => {
      if (url.endsWith('/health')) {
        return healthy ? jsonResponse({ status: 'ok' }) : jsonResponse({}, 503);
      }
      return jsonResponse({ text: '识别成功' });
    };
    const sidecar = new WhisperSidecar({
      dir,
      fetchImpl,
      spawnImpl,
      pollIntervalMs: 5,
      startupTimeoutMs: 1000,
      stopTimeoutMs: 200,
      log: { info() {}, warn() {} },
    });
    assert.equal(startCount, 0, 'constructing the client must not start the sidecar');
    assert.equal(await sidecar.transcribe(Buffer.from([1, 2, 3])), '识别成功');
    assert.equal(startCount, 1);
    assert.equal(await sidecar.transcribe(Buffer.from([4, 5, 6])), '识别成功');
    assert.equal(startCount, 1, 'ready sidecar is reused');
    await sidecar.close();
    assert.equal(stopCount, 1);
    const startCall = spawnCalls.find((call) => call.args.includes(path.join(dir, 'start-whisper.ps1')));
    assert.ok(startCall);
    assert.equal(startCall.command, 'powershell.exe');
    assert.ok(startCall.args.includes('-WaitSeconds'));
    assert.equal(startCall.args[startCall.args.indexOf('-WaitSeconds') + 1], '1');
    const stopCall = spawnCalls.find((call) => call.args.includes(path.join(dir, 'stop-whisper.ps1')));
    assert.ok(stopCall);
  });
});

test('a failed sidecar start returns asr_unavailable and a non-loopback URL is rejected', async () => {
  await withSidecarDir(async (dir) => {
    let healthy = false;
    const sidecar = new WhisperSidecar({
      dir,
      fetchImpl: async (url) => {
        if (url.endsWith('/health')) {
          return healthy ? jsonResponse({ status: 'ok' }) : jsonResponse({}, 503);
        }
        throw new Error('not used');
      },
      spawnImpl: () => {
        const child = fakeChild();
        setTimeout(() => child.emit('exit', 1), 5);
        return child;
      },
      pollIntervalMs: 5,
      startupTimeoutMs: 1000,
      stopTimeoutMs: 50,
      log: { info() {}, warn() {} },
    });
    await assert.rejects(
      sidecar.ensureReady(),
      (error) => error instanceof VoiceInputError && error.code === 'asr_unavailable',
    );
    await sidecar.close();
  });

  assert.throws(
    () => new WhisperSidecar({ dir: 'C:/nowhere', baseUrl: 'https://example.com:9000' }),
    /loopback/,
  );
});
