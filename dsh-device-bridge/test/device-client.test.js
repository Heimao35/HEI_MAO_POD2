import test from 'node:test';
import assert from 'node:assert/strict';
import net from 'node:net';
import { DeviceClient, DeviceLinkError } from '../lib/device-client.js';
import { encodeMessage, FrameParser, PROTOCOL_VERSION } from '../lib/frames.js';

async function waitFor(predicate, timeoutMs = 2000) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    if (predicate()) return;
    await new Promise((resolve) => setTimeout(resolve, 10));
  }
  throw new Error('timed out');
}

async function startFakeDevice({ unpairMode = 'ok', features = [] } = {}) {
  const messages = [];
  const connections = [];
  const behavior = { unpairMode, features };
  const server = net.createServer((socket) => {
    const parser = new FrameParser();
    const conn = {
      socket,
      messages: [],
      send(message) {
        socket.write(encodeMessage(message));
      },
    };
    connections.push(conn);
    socket.on('data', (chunk) => {
      for (const message of parser.push(chunk)) {
        conn.messages.push(message);
        messages.push(message);
        if (message.type === 'pair') {
          conn.send({
            v: PROTOCOL_VERSION,
            type: 'pair_result',
            ok: true,
            deviceId: 'pod-1',
            deviceName: 'HEI MAO POD',
            ...(behavior.features.length > 0 ? { features: behavior.features } : {}),
          });
        } else if (message.type === 'auth') {
          conn.send({
            v: PROTOCOL_VERSION,
            type: 'auth_result',
            ok: message.token === 'auth-good',
            ...(message.token === 'auth-good' && behavior.features.length > 0 ? { features: behavior.features } : {}),
            ...(message.token === 'auth-good' ? {} : { reason: 'auth_failed' }),
          });
        } else if (message.type === 'ping') {
          conn.send({ v: PROTOCOL_VERSION, type: 'pong', t: message.t });
        } else if (message.type === 'unpair') {
          if (behavior.unpairMode === 'ok') {
            conn.send({ v: PROTOCOL_VERSION, type: 'unpair_result', ok: true });
          } else if (behavior.unpairMode === 'auth_failed') {
            conn.send({ v: PROTOCOL_VERSION, type: 'unpair_result', ok: false, reason: 'auth_failed' });
          } else if (behavior.unpairMode === 'unsupported') {
            conn.send({ v: PROTOCOL_VERSION, type: 'error', code: 'unsupported_type', message: 'unpair is not supported' });
          }
          // unpairMode === 'timeout' deliberately sends no response.
        }
      }
    });
  });
  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  return {
    port: server.address().port,
    messages,
    connections,
    behavior,
    async close() {
      for (const conn of connections) {
        try { conn.socket.destroy(); } catch { /* ignore */ }
      }
      await new Promise((resolve) => server.close(resolve));
    },
  };
}

test('DeviceClient pairs, sends frames, receives device actions and keeps heartbeat alive', async () => {
  const fake = await startFakeDevice();
  const approvals = [];
  const stops = [];
  const pageRequests = [];
  const closed = [];
  const client = new DeviceClient({
    log: { info() {}, warn() {} },
    pcName: 'Test PC',
    heartbeatIntervalMs: 60,
    heartbeatTimeoutMs: 300,
    hooks: {
      onApproval: (message) => approvals.push(message),
      onStop: (message) => stops.push(message),
      onPageRequest: (message) => pageRequests.push(message),
      onClosed: (reason) => closed.push(reason),
    },
  });
  try {
    const result = await client.open({
      host: '127.0.0.1',
      port: fake.port,
      mode: 'pair',
      token: 'pair-token',
      timeoutMs: 500,
    });
    assert.equal(result.deviceId, 'pod-1');
    assert.equal(client.isConnected(), true);
    await waitFor(() => fake.messages.some((message) => message.type === 'pair'));
    const pair = fake.messages.find((message) => message.type === 'pair');
    assert.equal(pair.pcName, 'Test PC');
    assert.equal(pair.token, 'pair-token');

    assert.equal(client.send({
      v: PROTOCOL_VERSION,
      type: 'welcome',
      protocol: `dsh-device-bridge/${PROTOCOL_VERSION}`,
      pcName: 'Test PC',
    }), true);
    await waitFor(() => fake.messages.some((message) => message.type === 'welcome'));

    const connection = fake.connections[0];
    connection.send({ v: PROTOCOL_VERSION, type: 'approval', id: 'ap_1', decision: 'allow' });
    connection.send({ v: PROTOCOL_VERSION, type: 'stop', binding: 'binding-1', requestId: 'stop-1' });
    connection.send({ v: PROTOCOL_VERSION, type: 'page_request', binding: 'binding-1', turn: 3, page: 0 });
    await waitFor(() => approvals.length === 1 && stops.length === 1 && pageRequests.length === 1);
    assert.equal(approvals[0].id, 'ap_1');
    assert.equal(stops[0].binding, 'binding-1');
    assert.deepEqual(pageRequests[0], { v: PROTOCOL_VERSION, type: 'page_request', binding: 'binding-1', turn: 3, page: 0 });

    await waitFor(() => fake.messages.some((message) => message.type === 'ping'), 1000);
    await new Promise((resolve) => setTimeout(resolve, 200));
    assert.equal(client.isConnected(), true);

    client.close('test_done');
    await waitFor(() => closed.length === 1);
    assert.equal(closed[0], 'test_done');
    assert.equal(client.isConnected(), false);
  } finally {
    client.close('cleanup');
    await fake.close();
  }
});

test('DeviceClient records advertised handshake features and routes question answers', async () => {
  const fake = await startFakeDevice({ features: ['user-question-options'] });
  const answers = [];
  const client = new DeviceClient({
    log: { info() {}, warn() {} },
    pcName: 'Test PC',
    heartbeatIntervalMs: 1000,
    heartbeatTimeoutMs: 5000,
    hooks: { onQuestionAnswer: (message) => answers.push(message) },
  });
  try {
    await client.open({
      host: '127.0.0.1',
      port: fake.port,
      mode: 'pair',
      token: 'pair-token',
      timeoutMs: 500,
    });
    assert.equal(client.supports('user-question-options'), true);
    assert.equal(client.supports('something-else'), false);
    assert.equal(client.supports(123), false);

    const connection = fake.connections[0];
    connection.send({
      v: PROTOCOL_VERSION,
      type: 'question_answer',
      id: 'uq_1',
      answers: [{ id: 'mode', selected: ['Yes'] }],
    });
    await waitFor(() => answers.length === 1);
    assert.equal(answers[0].id, 'uq_1');
    assert.deepEqual(answers[0].answers, [{ id: 'mode', selected: ['Yes'] }]);
  } finally {
    client.close('cleanup');
    await fake.close();
  }
});

test('DeviceClient routes voice and prompt messages only after authentication', async () => {
  const fake = await startFakeDevice({ features: ['voice-input'] });
  const seen = {
    begin: [],
    chunk: [],
    end: [],
    prompt: [],
  };
  const client = new DeviceClient({
    log: { info() {}, warn() {} },
    pcName: 'Test PC',
    heartbeatIntervalMs: 1000,
    heartbeatTimeoutMs: 5000,
    hooks: {
      onVoiceBegin: (message) => seen.begin.push(message),
      onVoiceChunk: (message) => seen.chunk.push(message),
      onVoiceEnd: (message) => seen.end.push(message),
      onPrompt: (message) => seen.prompt.push(message),
    },
  });
  try {
    await client.open({
      host: '127.0.0.1',
      port: fake.port,
      mode: 'pair',
      token: 'pair-token',
      timeoutMs: 500,
    });
    assert.equal(client.supports('voice-input'), true);
    const connection = fake.connections[0];
    connection.send({ v: PROTOCOL_VERSION, type: 'voice_begin', id: 'voice-1', bytes: 100, chunks: 1 });
    connection.send({ v: PROTOCOL_VERSION, type: 'voice_chunk', id: 'voice-1', seq: 0, data: 'AA==' });
    connection.send({ v: PROTOCOL_VERSION, type: 'voice_end', id: 'voice-1', chunks: 1, bytes: 100 });
    connection.send({ v: PROTOCOL_VERSION, type: 'prompt', id: 'prompt-1', text: '你好' });
    await waitFor(() => seen.begin.length === 1 && seen.chunk.length === 1
      && seen.end.length === 1 && seen.prompt.length === 1);
    assert.equal(seen.begin[0].id, 'voice-1');
    assert.equal(seen.chunk[0].data, 'AA==');
    assert.equal(seen.end[0].bytes, 100);
    assert.equal(seen.prompt[0].text, '你好');
    assert.equal(client.isConnected(), true);

    const unauthenticated = new DeviceClient({
      log: { info() {}, warn() {} },
      pcName: 'Test PC',
      hooks: {
        onVoiceBegin: (message) => seen.begin.push(message),
        onVoiceChunk: (message) => seen.chunk.push(message),
        onVoiceEnd: (message) => seen.end.push(message),
        onPrompt: (message) => seen.prompt.push(message),
      },
    });
    unauthenticated.handleMessage({ v: PROTOCOL_VERSION, type: 'voice_begin', id: 'voice-9' });
    unauthenticated.handleMessage({ v: PROTOCOL_VERSION, type: 'voice_chunk', id: 'voice-9', seq: 0, data: '' });
    unauthenticated.handleMessage({ v: PROTOCOL_VERSION, type: 'voice_end', id: 'voice-9', chunks: 1, bytes: 0 });
    unauthenticated.handleMessage({ v: PROTOCOL_VERSION, type: 'prompt', id: 'prompt-9', text: 'hi' });
    assert.equal(seen.begin.length, 1);
    assert.equal(seen.chunk.length, 1);
    assert.equal(seen.end.length, 1);
    assert.equal(seen.prompt.length, 1);
  } finally {
    client.close('cleanup');
    await fake.close();
  }
});

test('DeviceClient authenticates existing pairings and reports rejected tokens', async () => {
  const fake = await startFakeDevice();
  const good = new DeviceClient({
    log: { info() {}, warn() {} },
    pcName: 'Test PC',
    heartbeatIntervalMs: 1000,
    heartbeatTimeoutMs: 5000,
  });
  const bad = new DeviceClient({
    log: { info() {}, warn() {} },
    pcName: 'Test PC',
  });
  try {
    const accepted = await good.open({
      host: '127.0.0.1',
      port: fake.port,
      mode: 'auth',
      token: 'auth-good',
      timeoutMs: 500,
    });
    assert.equal(accepted.ok, true);
    await waitFor(() => fake.messages.some((message) => message.type === 'auth' && message.token === 'auth-good'));

    await assert.rejects(
      () => bad.open({ host: '127.0.0.1', port: fake.port, mode: 'auth', token: 'auth-bad', timeoutMs: 500 }),
      (error) => error instanceof DeviceLinkError && error.code === 'auth_failed',
    );
    assert.equal(bad.isConnected(), false);
  } finally {
    good.close('cleanup');
    bad.close('cleanup');
    await fake.close();
  }
});

test('DeviceClient supports remote unpair on an active connection and on a fresh connection', async () => {
  const fake = await startFakeDevice();
  const active = new DeviceClient({
    log: { info() {}, warn() {} },
    pcName: 'Test PC',
    heartbeatIntervalMs: 1000,
    heartbeatTimeoutMs: 5000,
  });
  const temporary = new DeviceClient({
    log: { info() {}, warn() {} },
    pcName: 'Test PC',
  });
  try {
    await active.open({ host: '127.0.0.1', port: fake.port, mode: 'auth', token: 'auth-good', timeoutMs: 500 });
    const activeResult = await active.requestUnpair({ token: 'auth-good', timeoutMs: 500 });
    assert.equal(activeResult.ok, true);
    await waitFor(() => fake.messages.some((message) => message.type === 'unpair'));

    const freshResult = await temporary.open({
      host: '127.0.0.1',
      port: fake.port,
      mode: 'unpair',
      token: 'fresh-token',
      timeoutMs: 500,
    });
    assert.equal(freshResult.ok, true);
    const freshConnection = fake.connections.at(-1);
    assert.equal(freshConnection.messages[0].type, 'unpair');
    assert.equal(freshConnection.messages.some((message) => message.type === 'auth' || message.type === 'pair'), false);
    assert.equal(temporary.isConnected(), false);
  } finally {
    active.close('cleanup');
    temporary.close('cleanup');
    await fake.close();
  }
});

test('DeviceClient keeps unpair failures distinguishable from success', async () => {
  const fake = await startFakeDevice({ unpairMode: 'auth_failed' });
  const first = new DeviceClient({ log: { info() {}, warn() {} }, pcName: 'Test PC' });
  const second = new DeviceClient({ log: { info() {}, warn() {} }, pcName: 'Test PC' });
  const third = new DeviceClient({ log: { info() {}, warn() {} }, pcName: 'Test PC' });
  try {
    for (const client of [first, second, third]) {
      await client.open({ host: '127.0.0.1', port: fake.port, mode: 'auth', token: 'auth-good', timeoutMs: 500 });
    }
    await assert.rejects(
      () => first.requestUnpair({ token: 'auth-good', timeoutMs: 500 }),
      (error) => error instanceof DeviceLinkError && error.code === 'auth_failed',
    );

    fake.behavior.unpairMode = 'timeout';
    await assert.rejects(
      () => second.requestUnpair({ token: 'auth-good', timeoutMs: 80 }),
      (error) => error instanceof DeviceLinkError && error.code === 'unpair_timeout',
    );

    fake.behavior.unpairMode = 'unsupported';
    await assert.rejects(
      () => third.requestUnpair({ token: 'auth-good', timeoutMs: 500 }),
      (error) => error instanceof DeviceLinkError && error.code === 'unsupported_type',
    );
  } finally {
    first.close('cleanup');
    second.close('cleanup');
    third.close('cleanup');
    await fake.close();
  }
});
