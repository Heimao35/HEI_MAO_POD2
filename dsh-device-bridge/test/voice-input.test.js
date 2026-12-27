import test from 'node:test';
import assert from 'node:assert/strict';
import {
  VOICE_MAX_CHUNK_BYTES,
  VoiceInputManager,
  isValidMulawWav,
} from '../lib/voice-input.js';

async function waitFor(predicate, timeoutMs = 2000) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    if (predicate()) return;
    await new Promise((resolve) => setTimeout(resolve, 5));
  }
  throw new Error('condition was not reached');
}

function mulawWav(data) {
  const payload = Buffer.from(data);
  const wav = Buffer.alloc(44 + payload.length);
  wav.write('RIFF', 0, 'ascii');
  wav.writeUInt32LE(36 + payload.length, 4);
  wav.write('WAVE', 8, 'ascii');
  wav.write('fmt ', 12, 'ascii');
  wav.writeUInt32LE(16, 16);
  wav.writeUInt16LE(7, 20);
  wav.writeUInt16LE(1, 22);
  wav.writeUInt32LE(16_000, 24);
  wav.writeUInt32LE(16_000, 28);
  wav.writeUInt16LE(1, 32);
  wav.writeUInt16LE(8, 34);
  wav.write('data', 36, 'ascii');
  wav.writeUInt32LE(payload.length, 40);
  payload.copy(wav, 44);
  return wav;
}

function voiceAudio(size = 6000) {
  const data = Buffer.alloc(size);
  for (let index = 0; index < data.length; index += 1) data[index] = (index * 37 + 11) & 0xff;
  return mulawWav(data);
}

function chunksOf(buffer, max = VOICE_MAX_CHUNK_BYTES) {
  const chunks = [];
  for (let offset = 0; offset < buffer.length; offset += max) {
    chunks.push(buffer.subarray(offset, offset + max));
  }
  return chunks;
}

function beginMessage(id, wav, chunks, overrides = {}) {
  return {
    v: 5,
    type: 'voice_begin',
    id,
    format: 'wav_mulaw',
    sampleRate: 16_000,
    channels: 1,
    bits: 8,
    durationMs: 1000,
    bytes: wav.length,
    chunks,
    ...overrides,
  };
}

function chunkMessages(id, chunks) {
  return chunks.map((chunk, seq) => ({
    v: 5,
    type: 'voice_chunk',
    id,
    seq,
    data: chunk.toString('base64'),
  }));
}

function endMessage(id, wav, chunks, overrides = {}) {
  return {
    v: 5,
    type: 'voice_end',
    id,
    chunks,
    bytes: wav.length,
    ...overrides,
  };
}

function createHarness(overrides = {}) {
  const results = [];
  const transcribeCalls = [];
  const logs = [];
  const client = { name: 'device-1' };
  const manager = new VoiceInputManager({
    transcribe: (wav, options) => {
      transcribeCalls.push({ wav, options });
      return Promise.resolve('你好世界');
    },
    sendResult: (target, message) => {
      results.push({ target, message });
      return true;
    },
    log: {
      info: (...args) => logs.push(args.join(' ')),
      warn: (...args) => logs.push(args.join(' ')),
    },
    idleTimeoutMs: 1000,
    transcriptionTimeoutMs: 1000,
    ...overrides,
  });
  return { manager, client, results, transcribeCalls, logs };
}

test('multi-chunk voice uploads decode each chunk independently and assemble the exact WAV', async () => {
  const wav = mulawWav(voiceAudio(6000).subarray(44));
  const chunks = chunksOf(wav);
  assert.equal(chunks.length, 2);
  assert.ok(chunks[1].length < VOICE_MAX_CHUNK_BYTES);
  const { manager, client, results, transcribeCalls, logs } = createHarness();

  manager.begin(client, beginMessage('voice-7', wav, chunks.length));
  for (const chunk of chunkMessages('voice-7', chunks)) manager.chunk(client, chunk);
  assert.equal(results.length, 0, 'no result is sent while the upload is still open');
  manager.end(client, endMessage('voice-7', wav, chunks.length));
  await waitFor(() => results.length === 1);

  assert.equal(transcribeCalls.length, 1);
  assert.deepEqual(transcribeCalls[0].wav, wav);
  assert.equal(transcribeCalls[0].options.id, 'voice-7');
  assert.equal(transcribeCalls[0].options.audioBytes, wav.length - 44);
  assert.deepEqual(results[0], {
    target: client,
    message: { v: 5, type: 'voice_result', id: 'voice-7', ok: true, text: '你好世界' },
  });
  assert.equal(logs.join('\n').includes('你好世界'), false, 'recognized text must not be logged');
});

test('single chunk, shorter final chunk and empty chunk boundaries are handled', async () => {
  const wav = mulawWav(voiceAudio(900).subarray(44));

  // A single complete chunk.
  {
    const { manager, client, results } = createHarness();
    const chunks = chunksOf(wav, 4096);
    assert.equal(chunks.length, 1);
    manager.begin(client, beginMessage('voice-1', wav, 1));
    manager.chunk(client, chunkMessages('voice-1', chunks)[0]);
    manager.end(client, endMessage('voice-1', wav, 1));
    await waitFor(() => results.length === 1);
    assert.equal(results[0].message.ok, true);
  }

  // A short last chunk is already covered by the multi-chunk test; this case
  // uses one data-bearing chunk followed by an empty, zero-byte last chunk.
  {
    const { manager, client, results, transcribeCalls } = createHarness();
    manager.begin(client, beginMessage('voice-2', wav, 2));
    manager.chunk(client, {
      v: 5,
      type: 'voice_chunk',
      id: 'voice-2',
      seq: 0,
      data: wav.toString('base64'),
    });
    manager.chunk(client, {
      v: 5,
      type: 'voice_chunk',
      id: 'voice-2',
      seq: 1,
      data: '',
    });
    manager.end(client, endMessage('voice-2', wav, 2));
    await waitFor(() => results.length === 1);
    assert.equal(results[0].message.ok, true);
    assert.deepEqual(transcribeCalls[0].wav, wav);
  }
});

test('missing, duplicate, out-of-order chunks and invalid WAV metadata return invalid_audio', async () => {
  const smallWav = mulawWav(voiceAudio(950).subarray(44));
  const largeWav = mulawWav(voiceAudio(6000).subarray(44));
  const smallChunks = chunksOf(smallWav);
  const largeChunks = chunksOf(largeWav);
  assert.equal(smallChunks.length, 1);
  assert.equal(largeChunks.length, 2);

  const cases = [
    {
      name: 'missing final chunk',
      begin: beginMessage('voice-1', largeWav, 2),
      chunks: chunkMessages('voice-1', largeChunks).slice(0, 1),
      end: endMessage('voice-1', largeWav, 2),
    },
    {
      name: 'duplicate seq',
      begin: beginMessage('voice-1', largeWav, 2),
      chunks: [
        { v: 5, type: 'voice_chunk', id: 'voice-1', seq: 0, data: largeChunks[0].toString('base64') },
        { v: 5, type: 'voice_chunk', id: 'voice-1', seq: 0, data: largeChunks[0].toString('base64') },
      ],
      end: endMessage('voice-1', largeWav, 2),
    },
    {
      name: 'out-of-order seq',
      begin: beginMessage('voice-1', largeWav, 2),
      chunks: [
        { v: 5, type: 'voice_chunk', id: 'voice-1', seq: 1, data: largeChunks[1].toString('base64') },
        { v: 5, type: 'voice_chunk', id: 'voice-1', seq: 0, data: largeChunks[0].toString('base64') },
      ],
      end: endMessage('voice-1', largeWav, 2),
    },
    {
      name: 'end byte mismatch',
      begin: beginMessage('voice-1', smallWav, 1),
      chunks: chunkMessages('voice-1', smallChunks),
      end: endMessage('voice-1', smallWav, 1, { bytes: smallWav.length - 1 }),
    },
    {
      name: 'invalid WAV header',
      begin: beginMessage('voice-1', smallWav, 1),
      chunks: [{
        v: 5,
        type: 'voice_chunk',
        id: 'voice-1',
        seq: 0,
        data: Buffer.alloc(smallWav.length, 0x7f).toString('base64'),
      }],
      end: endMessage('voice-1', smallWav, 1),
    },
    {
      name: 'begin format mismatch',
      begin: beginMessage('voice-1', smallWav, 1, { format: 'wav_pcm', sampleRate: 8_000 }),
      chunks: chunkMessages('voice-1', smallChunks),
      end: endMessage('voice-1', smallWav, 1),
    },
  ];

  for (const entry of cases) {
    const { manager, client, results, transcribeCalls } = createHarness();
    manager.begin(client, entry.begin);
    for (const chunk of entry.chunks) manager.chunk(client, chunk);
    manager.end(client, entry.end);
    await waitFor(() => results.length === 1, 1000);
    assert.equal(results[0].message.ok, false, entry.name);
    assert.equal(results[0].message.code, 'invalid_audio', entry.name);
    assert.equal(transcribeCalls.length, 0, entry.name);
  }
});

test('stale uploads are discarded by idle timeout, replacement begin and client close', async () => {
  // Idle upload: a late end is treated as an invalid/missing upload.
  {
    const { manager, client, results } = createHarness({ idleTimeoutMs: 20 });
    const wav = mulawWav(voiceAudio(500).subarray(44));
    manager.begin(client, beginMessage('voice-1', wav, 1));
    await new Promise((resolve) => setTimeout(resolve, 50));
    assert.equal(results.length, 0, 'discarding an incomplete upload must not send a result');
    manager.end(client, endMessage('voice-1', wav, 1));
    await waitFor(() => results.length === 1);
    assert.equal(results[0].message.code, 'invalid_audio');
  }

  // A new begin on the same connection replaces the old incomplete upload.
  {
    const { manager, client, results } = createHarness();
    const oldWav = mulawWav(voiceAudio(500).subarray(44));
    const newWav = mulawWav(voiceAudio(700).subarray(44));
    manager.begin(client, beginMessage('voice-1', oldWav, 1));
    manager.chunk(client, chunkMessages('voice-1', chunksOf(oldWav))[0]);
    manager.begin(client, beginMessage('voice-2', newWav, 1));
    manager.chunk(client, chunkMessages('voice-2', chunksOf(newWav))[0]);
    manager.end(client, endMessage('voice-2', newWav, 1));
    await waitFor(() => results.length === 1);
    assert.equal(results[0].message.id, 'voice-2');
    assert.equal(results[0].message.ok, true);
  }

  // Dropping a client aborts an in-flight transcription and never sends a
  // late result.
  {
    let aborted = false;
    let release;
    const { manager, client, results } = createHarness({
      transcribe: (wav, options) => new Promise((resolve, reject) => {
        release = resolve;
        options.signal.addEventListener('abort', () => {
          aborted = true;
          const error = new Error('aborted');
          error.name = 'AbortError';
          reject(error);
        }, { once: true });
      }),
    });
    const wav = mulawWav(voiceAudio(300).subarray(44));
    manager.begin(client, beginMessage('voice-3', wav, 1));
    manager.chunk(client, chunkMessages('voice-3', chunksOf(wav))[0]);
    manager.end(client, endMessage('voice-3', wav, 1));
    await waitFor(() => typeof release === 'function');
    manager.dropClient(client);
    release('迟到文本');
    await new Promise((resolve) => setTimeout(resolve, 30));
    assert.equal(aborted, true);
    assert.equal(results.length, 0);
  }
});

test('a hung transcription is aborted and answered with asr_timeout before the device deadline', async () => {
  let signal = null;
  const { manager, client, results } = createHarness({
    transcriptionTimeoutMs: 25,
    transcribe: (wav, options) => {
      signal = options.signal;
      return new Promise(() => {});
    },
  });
  const wav = mulawWav(voiceAudio(300).subarray(44));
  manager.begin(client, beginMessage('voice-1', wav, 1));
  manager.chunk(client, chunkMessages('voice-1', chunksOf(wav))[0]);
  manager.end(client, endMessage('voice-1', wav, 1));
  await waitFor(() => results.length === 1);
  assert.equal(results[0].message.ok, false);
  assert.equal(results[0].message.code, 'asr_timeout');
  assert.equal(signal.aborted, true);
});

test('recognized empty/oversized/ill-formed text and sidecar failures become explicit errors', async () => {
  const wav = mulawWav(voiceAudio(300).subarray(44));
  const chunks = chunksOf(wav);

  const cases = [
    { name: 'empty text', value: '   ', code: 'empty_text' },
    { name: 'too long text', value: '啊'.repeat(400), code: 'text_too_long' },
    { name: 'ill-formed text', value: '\ud800', code: 'asr_failed' },
    {
      name: 'service failure',
      error: Object.assign(new Error('offline'), { code: 'asr_unavailable' }),
      code: 'asr_unavailable',
    },
  ];

  for (const entry of cases) {
    const { manager, client, results } = createHarness({
      transcribe: () => entry.error
        ? Promise.reject(entry.error)
        : Promise.resolve(entry.value),
    });
    manager.begin(client, beginMessage('voice-1', wav, 1));
    manager.chunk(client, chunkMessages('voice-1', chunks)[0]);
    manager.end(client, endMessage('voice-1', wav, 1));
    await waitFor(() => results.length === 1);
    assert.equal(results[0].message.ok, false, entry.name);
    assert.equal(results[0].message.code, entry.code, entry.name);
    assert.equal(typeof results[0].message.message, 'string', entry.name);
    assert.ok(Buffer.byteLength(results[0].message.message, 'utf8') <= 127, entry.name);
  }
});

test('the WAV validator requires the fixed 44-byte mu-law format', () => {
  const wav = mulawWav(voiceAudio(500).subarray(44));
  assert.equal(isValidMulawWav(wav), true);
  const badFormat = Buffer.from(wav);
  badFormat.writeUInt16LE(1, 20);
  assert.equal(isValidMulawWav(badFormat), false);
  const badLength = Buffer.from(wav);
  badLength.writeUInt32LE(wav.length - 44 - 1, 40);
  assert.equal(isValidMulawWav(badLength), false);
});
