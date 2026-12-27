import test from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { DeviceBridge } from '../lib/bridge.js';
import { VOICE_INPUT_FEATURE } from '../lib/voice-errors.js';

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

function voiceFrames(wav, id = 'voice-1') {
  return {
    begin: {
      v: 5,
      type: 'voice_begin',
      id,
      format: 'wav_mulaw',
      sampleRate: 16_000,
      channels: 1,
      bits: 8,
      durationMs: 500,
      bytes: wav.length,
      chunks: 1,
    },
    chunk: {
      v: 5,
      type: 'voice_chunk',
      id,
      seq: 0,
      data: wav.toString('base64'),
    },
    end: { v: 5, type: 'voice_end', id, chunks: 1, bytes: wav.length },
  };
}

function makeAgent(id = 'session-1') {
  return {
    id,
    status: 'idle',
    session: {
      id,
      seq: 0,
      title: 'Voice Test Session',
      header: { cwd: '/workspace' },
    },
    followup() {},
    cancel() {},
  };
}

function makeClient({ voice = true } = {}) {
  const messages = [];
  let connected = true;
  return {
    messages,
    isConnected: () => connected,
    supports: (feature) => voice && feature === VOICE_INPUT_FEATURE,
    send: (message) => {
      messages.push(message);
      return true;
    },
    close: () => { connected = false; },
  };
}

async function makeHarness({
  agent = makeAgent(),
  client = makeClient(),
  sessionController = null,
  voiceService = null,
  promptTimeoutMs = 2000,
} = {}) {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'dsh-device-bridge-voice-prompt-'));
  const bridge = new DeviceBridge({
    ctx: { get() { return undefined; } },
    dataDir: dir,
    discovery: { port: 47_320, scan: async () => [], close() {} },
    adminPort: 0,
    log: { info() {}, warn() {} },
    voiceService: voiceService ?? {
      async transcribe() { return '识别成功'; },
      async close() {},
    },
    sessionController,
    promptTimeoutMs,
  });
  if (agent) {
    bridge.seedAgents([agent]);
    bridge.mirror.setFocusedSession(agent.id);
  }
  bridge.currentClient = client;
  return {
    bridge,
    client,
    agent,
    dir,
    async cleanup() {
      bridge.currentClient = null;
      await bridge.close();
      fs.rmSync(dir, { recursive: true, force: true });
    },
  };
}

function promptResult(messages, id) {
  return messages.find((message) => message.type === 'prompt_result' && message.id === id);
}

function assertPromptFailure(messages, id, code) {
  const message = promptResult(messages, id);
  assert.ok(message, `missing prompt_result for ${id}`);
  assert.equal(message.ok, false);
  assert.equal(message.code, code);
  assert.equal(typeof message.message, 'string');
  assert.ok(Buffer.byteLength(message.message, 'utf8') <= 127);
}

test('a device prompt is submitted through sessionController in queue mode and its id is echoed', async () => {
  const calls = [];
  const sessionController = {
    async prompt(request, signal) {
      calls.push({ request, signal });
      return { accepted: true };
    },
  };
  const { bridge, client, agent, cleanup } = await makeHarness({ sessionController });
  try {
    await bridge.handleDevicePrompt(client, {
      v: 5,
      type: 'prompt',
      id: 'prompt-1',
      text: '  帮我看一下当前项目状态  ',
    });

    assert.equal(calls.length, 1);
    assert.equal(calls[0].request.sessionId, agent.id);
    assert.equal(calls[0].request.mode, 'queue');
    assert.equal(calls[0].request.requestId.startsWith('device-'), true);
    assert.deepEqual(calls[0].request.content, [{
      type: 'text',
      text: '  帮我看一下当前项目状态  ',
    }]);
    assert.ok(calls[0].signal instanceof AbortSignal);
    assert.deepEqual(client.messages, [{ v: 5, type: 'prompt_result', id: 'prompt-1', ok: true }]);
    assert.equal(client.messages.some((message) => message.type === 'reset' || message.type === 'update'), false);

    // Repeating the same prompt id is idempotent: the cached result is resent
    // and the DSH Host interface is not called again.
    await bridge.handleDevicePrompt(client, {
      v: 5,
      type: 'prompt',
      id: 'prompt-1',
      text: '  帮我看一下当前项目状态  ',
    });
    assert.equal(calls.length, 1);
    assert.deepEqual(promptResult(client.messages, 'prompt-1'), {
      v: 5, type: 'prompt_result', id: 'prompt-1', ok: true,
    });
    assert.equal(client.messages.filter((message) => message.type === 'prompt_result').length, 2);
  } finally {
    await cleanup();
  }
});

test('prompt validation and state gates return the documented error codes', async () => {
  const calls = [];
  const sessionController = {
    async prompt(request) {
      calls.push(request);
      return { accepted: true };
    },
  };
  const { bridge, client, agent, cleanup } = await makeHarness({ sessionController });
  const originalHasPending = bridge.broker.hasPending.bind(bridge.broker);
  try {
    await bridge.handleDevicePrompt(client, { v: 5, type: 'prompt', id: 'prompt-1', text: '   ' });
    assertPromptFailure(client.messages, 'prompt-1', 'invalid_text');

    await bridge.handleDevicePrompt(client, {
      v: 5, type: 'prompt', id: 'prompt-2', text: 'a'.repeat(1025),
    });
    assertPromptFailure(client.messages, 'prompt-2', 'invalid_text');
    assert.equal(calls.length, 0);

    bridge.mirror.setFocusedSession(null);
    await bridge.handleDevicePrompt(client, { v: 5, type: 'prompt', id: 'prompt-3', text: '有会话吗' });
    assertPromptFailure(client.messages, 'prompt-3', 'no_session');
    bridge.mirror.setFocusedSession(agent.id);

    agent.status = 'running';
    await bridge.handleDevicePrompt(client, { v: 5, type: 'prompt', id: 'prompt-4', text: '运行中' });
    assertPromptFailure(client.messages, 'prompt-4', 'agent_busy');
    agent.status = 'idle';

    bridge.broker.hasPending = () => true;
    await bridge.handleDevicePrompt(client, { v: 5, type: 'prompt', id: 'prompt-5', text: '等待审批' });
    assertPromptFailure(client.messages, 'prompt-5', 'approval_pending');
    bridge.broker.hasPending = originalHasPending;

    bridge.testRun = { id: 'simulated-test' };
    await bridge.handleDevicePrompt(client, { v: 5, type: 'prompt', id: 'prompt-6', text: '测试中' });
    assertPromptFailure(client.messages, 'prompt-6', 'test_running');
    bridge.testRun = null;

    const unsupported = makeClient({ voice: false });
    bridge.currentClient = unsupported;
    await bridge.handleDevicePrompt(unsupported, { v: 5, type: 'prompt', id: 'prompt-7', text: '没有能力' });
    assertPromptFailure(unsupported.messages, 'prompt-7', 'unsupported');
    bridge.currentClient = client;

    const old = makeClient();
    await bridge.handleDevicePrompt(old, { v: 5, type: 'prompt', id: 'prompt-8', text: '旧连接' });
    assert.equal(old.messages.length, 0);

    bridge.setSessionController(null);
    await bridge.handleDevicePrompt(client, { v: 5, type: 'prompt', id: 'prompt-9', text: '没有接口' });
    assertPromptFailure(client.messages, 'prompt-9', 'submit_failed');
    assert.equal(calls.length, 0);
  } finally {
    bridge.broker.hasPending = originalHasPending;
    await cleanup();
  }
});

test('prompt_result follows the DSH Host acceptance and failure codes', async () => {
  let mode = 'busy';
  const sessionController = {
    async prompt() {
      if (mode === 'busy') {
        const error = new Error('busy');
        error.code = 'session/agent-busy';
        throw error;
      }
      if (mode === 'missing') {
        const error = new Error('not found');
        error.code = 'session/not-found';
        throw error;
      }
      const error = new Error('unexpected');
      error.code = 'gateway/internal';
      throw error;
    },
  };
  const { bridge, client, cleanup } = await makeHarness({ sessionController });
  try {
    await bridge.handleDevicePrompt(client, { v: 5, type: 'prompt', id: 'prompt-1', text: '失败一' });
    assertPromptFailure(client.messages, 'prompt-1', 'agent_busy');

    mode = 'missing';
    await bridge.handleDevicePrompt(client, { v: 5, type: 'prompt', id: 'prompt-2', text: '失败二' });
    assertPromptFailure(client.messages, 'prompt-2', 'no_session');

    mode = 'other';
    await bridge.handleDevicePrompt(client, { v: 5, type: 'prompt', id: 'prompt-3', text: '失败三' });
    assertPromptFailure(client.messages, 'prompt-3', 'submit_failed');
  } finally {
    await cleanup();
  }
});

test('a prompt submission that never settles returns submit_failed within the device budget', async () => {
  let signal = null;
  const sessionController = {
    prompt(request, abortSignal) {
      signal = abortSignal;
      return new Promise(() => {});
    },
  };
  const { bridge, client, cleanup } = await makeHarness({ sessionController, promptTimeoutMs: 25 });
  try {
    await bridge.handleDevicePrompt(client, {
      v: 5, type: 'prompt', id: 'prompt-1', text: '不会完成的提交',
    });
    assertPromptFailure(client.messages, 'prompt-1', 'submit_failed');
    assert.equal(signal.aborted, true);
  } finally {
    await cleanup();
  }
});

test('duplicate and additional prompt ids while one is in flight do not double-submit', async () => {
  let resolvePrompt = null;
  const calls = [];
  const sessionController = {
    prompt(request) {
      calls.push(request);
      return new Promise((resolve) => { resolvePrompt = resolve; });
    },
  };
  const { bridge, client, cleanup } = await makeHarness({ sessionController });
  try {
    const first = bridge.handleDevicePrompt(client, {
      v: 5, type: 'prompt', id: 'prompt-1', text: '第一条',
    });
    await waitFor(() => calls.length === 1 && typeof resolvePrompt === 'function');

    await bridge.handleDevicePrompt(client, {
      v: 5, type: 'prompt', id: 'prompt-1', text: '第一条',
    });
    assert.equal(calls.length, 1);
    assert.equal(client.messages.length, 0, 'the in-flight id has not produced a result yet');

    await bridge.handleDevicePrompt(client, {
      v: 5, type: 'prompt', id: 'prompt-2', text: '第二条',
    });
    assert.equal(calls.length, 1);
    assertPromptFailure(client.messages, 'prompt-2', 'agent_busy');
    assert.equal(client.messages.filter((message) => message.id === 'prompt-1').length, 0);

    resolvePrompt({ accepted: true });
    await first;
    assert.equal(calls.length, 1);
    assert.deepEqual(promptResult(client.messages, 'prompt-1'), {
      v: 5, type: 'prompt_result', id: 'prompt-1', ok: true,
    });
    assert.equal(client.messages.filter((message) => message.type === 'prompt_result').length, 2);
  } finally {
    await cleanup();
  }
});

test('a prompt in flight is aborted without a late result when the device disconnects', async () => {
  let promptSignal = null;
  let resolvePrompt = null;
  const sessionController = {
    prompt(request, signal) {
      promptSignal = signal;
      return new Promise((resolve) => { resolvePrompt = resolve; });
    },
  };
  const { bridge, client, cleanup } = await makeHarness({ sessionController });
  try {
    const pending = bridge.handleDevicePrompt(client, {
      v: 5, type: 'prompt', id: 'prompt-1', text: '等待中的任务',
    });
    await waitFor(() => promptSignal !== null);
    bridge.currentClient = null;
    bridge.handleClientClosed(client, 'device_disconnected');
    assert.equal(promptSignal.aborted, true);
    resolvePrompt({ accepted: true });
    await pending;
    assert.equal(client.messages.length, 0);
  } finally {
    await cleanup();
  }
});

test('a device disconnect aborts in-flight voice work without a late result', async () => {
  let signal = null;
  let transcribeStarted = false;
  const voiceService = {
    transcribe(wav, options) {
      signal = options.signal;
      transcribeStarted = true;
      return new Promise(() => {});
    },
    async close() {},
  };
  const client = makeClient();
  const { bridge, cleanup } = await makeHarness({
    client,
    agent: null,
    voiceService,
  });
  try {
    const wav = mulawWav(Buffer.from([9, 8, 7, 6]));
    const frames = voiceFrames(wav);
    bridge.handleDeviceVoiceBegin(client, frames.begin);
    bridge.handleDeviceVoiceChunk(client, frames.chunk);
    bridge.handleDeviceVoiceEnd(client, frames.end);
    await waitFor(() => transcribeStarted);
    bridge.currentClient = null;
    bridge.handleClientClosed(client, 'device_disconnected');
    assert.equal(signal.aborted, true);
    await new Promise((resolve) => setTimeout(resolve, 30));
    assert.equal(client.messages.length, 0);
  } finally {
    await cleanup();
  }
});

test('bridge shutdown closes the injected voice sidecar service', async () => {
  let closeCount = 0;
  const voiceService = {
    async transcribe() { return '不会使用'; },
    async close() { closeCount += 1; },
  };
  const harness = await makeHarness({
    client: makeClient(),
    agent: null,
    voiceService,
  });
  await harness.cleanup();
  assert.equal(closeCount, 1);
});

test('voice messages are accepted only from the current voice-capable connection', async () => {
  const transcribeCalls = [];
  const voiceService = {
    async transcribe(wav, options) {
      transcribeCalls.push({ wav, options });
      return '语音文本';
    },
    async close() {},
  };
  const current = makeClient();
  const old = makeClient();
  const unsupported = makeClient({ voice: false });
  const { bridge, cleanup } = await makeHarness({
    client: current,
    agent: null,
    voiceService,
  });
  try {
    const wav = mulawWav(Buffer.from([1, 2, 3, 4, 5, 6]));
    const frames = voiceFrames(wav);
    bridge.handleDeviceVoiceBegin(current, frames.begin);
    bridge.handleDeviceVoiceChunk(current, frames.chunk);
    bridge.handleDeviceVoiceEnd(current, frames.end);
    await waitFor(() => current.messages.length === 1);
    assert.deepEqual(current.messages[0], {
      v: 5, type: 'voice_result', id: 'voice-1', ok: true, text: '语音文本',
    });
    assert.equal(transcribeCalls.length, 1);

    // A different connection is ignored even if it advertises the feature.
    bridge.handleDeviceVoiceBegin(old, { ...frames.begin, id: 'voice-2' });
    bridge.handleDeviceVoiceChunk(old, { ...frames.chunk, id: 'voice-2' });
    bridge.handleDeviceVoiceEnd(old, { ...frames.end, id: 'voice-2' });
    // A current connection without voice-input is ignored too.
    bridge.currentClient = unsupported;
    bridge.handleDeviceVoiceBegin(unsupported, { ...frames.begin, id: 'voice-3' });
    bridge.handleDeviceVoiceChunk(unsupported, { ...frames.chunk, id: 'voice-3' });
    bridge.handleDeviceVoiceEnd(unsupported, { ...frames.end, id: 'voice-3' });
    await new Promise((resolve) => setTimeout(resolve, 40));
    assert.equal(transcribeCalls.length, 1);
    assert.equal(old.messages.length, 0);
    assert.equal(unsupported.messages.length, 0);
  } finally {
    await cleanup();
  }
});
