import test from 'node:test';
import assert from 'node:assert/strict';
import dgram from 'node:dgram';
import { randomBytes } from 'node:crypto';
import fs from 'node:fs';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';
import { DeviceBridge } from '../lib/bridge.js';
import { DEVICE_TEST_FILLER_STEPS, DEVICE_TEST_SESSION_TITLE } from '../lib/device-test.js';
import { DiscoveryClient, PROTOCOL_ID } from '../lib/discovery.js';
import { encodeMessage, FrameParser, PROTOCOL_VERSION } from '../lib/frames.js';

async function waitFor(predicate, timeoutMs = 4000) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    if (predicate()) return;
    await new Promise((resolve) => setTimeout(resolve, 10));
  }
  throw new Error('condition was not reached');
}

async function startFakeDevice({ unpairMode = 'ok', closeAfterUnpair = true, features = [] } = {}) {
  const state = {
    deviceId: 'device-1',
    deviceName: 'HEI MAO POD',
    paired: false,
    token: null,
    pairingOpen: true,
    tcpPort: null,
  };
  const behavior = {
    unpairMode,
    closeAfterUnpair,
    pairResult: 'ok',
    udpEnabled: true,
    tcpEnabled: true,
    features,
  };
  const messages = [];
  const connections = [];
  const tcp = net.createServer((socket) => {
    if (!behavior.tcpEnabled) {
      socket.destroy();
      return;
    }
    const parser = new FrameParser();
    const conn = {
      socket,
      messages: [],
      authenticated: false,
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
          if (behavior.pairResult === 'not_pairing') {
            conn.send({ v: PROTOCOL_VERSION, type: 'pair_result', ok: false, reason: 'not_pairing' });
            continue;
          }
          state.paired = true;
          state.token = message.token;
          state.pairingOpen = false;
          conn.authenticated = true;
          conn.send({
            v: PROTOCOL_VERSION,
            type: 'pair_result',
            ok: true,
            deviceId: state.deviceId,
            deviceName: state.deviceName,
            ...(behavior.features.length > 0 ? { features: behavior.features } : {}),
          });
        } else if (message.type === 'auth') {
          const ok = state.paired && message.token === state.token;
          conn.authenticated = ok;
          conn.send({
            v: PROTOCOL_VERSION,
            type: 'auth_result',
            ok,
            ...(ok && behavior.features.length > 0 ? { features: behavior.features } : {}),
            ...(ok ? {} : { reason: 'auth_failed' }),
          });
        } else if (message.type === 'ping') {
          conn.send({ v: PROTOCOL_VERSION, type: 'pong', t: message.t });
        } else if (message.type === 'unpair') {
          if (behavior.unpairMode === 'ok') {
            state.paired = false;
            state.token = null;
            state.pairingOpen = false;
            conn.send({ v: PROTOCOL_VERSION, type: 'unpair_result', ok: true });
            if (behavior.closeAfterUnpair) socket.end();
          } else if (behavior.unpairMode === 'auth_failed') {
            conn.send({ v: PROTOCOL_VERSION, type: 'unpair_result', ok: false, reason: 'auth_failed' });
          } else if (behavior.unpairMode === 'unsupported') {
            conn.send({ v: PROTOCOL_VERSION, type: 'error', code: 'unsupported_type', message: 'unpair is not supported' });
          }
          // unpairMode === 'timeout' deliberately sends no response.
        }
      }
    });
    socket.on('error', () => {});
  });
  await new Promise((resolve) => tcp.listen(0, '127.0.0.1', resolve));
  state.tcpPort = tcp.address().port;

  const udp = dgram.createSocket('udp4');
  udp.on('message', (buffer, rinfo) => {
    if (!behavior.udpEnabled) return;
    let query;
    try {
      query = JSON.parse(buffer.toString('utf8'));
    } catch {
      return;
    }
    if (query.v !== PROTOCOL_VERSION || query.type !== 'discover') return;
    const reply = {
      v: PROTOCOL_VERSION,
      type: 'announce',
      protocol: PROTOCOL_ID,
      nonce: query.nonce,
      deviceId: state.deviceId,
      deviceName: state.deviceName,
      tcpPort: state.tcpPort,
      paired: state.paired,
      pairingOpen: state.pairingOpen,
    };
    udp.send(Buffer.from(JSON.stringify(reply)), rinfo.port, rinfo.address);
  });
  await new Promise((resolve) => udp.bind(0, '127.0.0.1', resolve));

  return {
    state,
    behavior,
    messages,
    connections,
    udpPort: udp.address().port,
    current() {
      return connections.at(-1) ?? null;
    },
    send(message) {
      this.current()?.send(message);
    },
    dropCurrent() {
      try { this.current()?.socket.destroy(); } catch { /* ignore */ }
    },
    async close() {
      for (const conn of connections) {
        try { conn.socket.destroy(); } catch { /* ignore */ }
      }
      await new Promise((resolve) => tcp.close(resolve));
      await new Promise((resolve) => udp.close(resolve));
    },
  };
}

function updateWithOp(messages, predicate) {
  return messages.find((message) => message.type === 'update' && message.ops.some(predicate));
}

function sessionEvent(type, data, seq, time = Date.now()) {
  return { type, seq, time, data };
}

function assistantEvent(turn, step, seq, time, content) {
  return sessionEvent('assistant/message', {
    turn,
    step,
    message: { role: 'assistant', content },
  }, seq, time);
}

function toolCallEvent(turn, step, seq, time, callId, name, args = {}) {
  return sessionEvent('tool/call', {
    turn,
    step,
    callId,
    name,
    arguments: args,
  }, seq, time);
}

function toolResultEvent(turn, step, seq, time, callId, { isError = false, text = 'result', meta } = {}) {
  return sessionEvent('tool/result', {
    turn,
    step,
    ...(meta !== undefined ? { meta } : {}),
    message: {
      role: 'tool',
      toolCallId: callId,
      isError,
      content: [{ type: 'text', text }],
    },
  }, seq, time);
}

function collectPage(messages, turn, page) {
  let begin = null;
  let end = null;
  let parts = 0;
  const items = [];
  for (const message of messages) {
    if (message.type === 'page_begin' && message.turn === turn && message.page === page) {
      begin = message;
      parts = 0;
      items.length = 0;
    } else if (message.type === 'page_items' && message.turn === turn && message.page === page && begin) {
      parts += 1;
      items.push(...message.items);
    } else if (message.type === 'page_end' && message.turn === turn && message.page === page && begin) {
      end = message;
      break;
    }
  }
  return begin ? { begin, end, parts, items } : null;
}

async function fetchPage(connection, binding, turn, page) {
  const start = connection.messages.length;
  connection.send({ v: PROTOCOL_VERSION, type: 'page_request', binding, turn, page });
  await waitFor(() => connection.messages.slice(start).some((message) => (
    message.type === 'page_end' && message.turn === turn && message.page === page
  )));
  return collectPage(connection.messages.slice(start), turn, page);
}

function makeTestBridge(dir, fake, options = {}) {
  const discovery = new DiscoveryClient({
    targets: [{ host: '127.0.0.1', port: fake.udpPort }],
    timeoutMs: 200,
    log: { warn() {} },
  });
  const bridge = new DeviceBridge({
    ctx: { get() { return undefined; } },
    dataDir: dir,
    discovery,
    adminPort: 0,
    pcName: 'Test PC',
    log: { info() {}, warn() {} },
    searchTimeoutMs: 200,
    authTimeoutMs: 600,
    pairTimeoutMs: 800,
    unpairTimeoutMs: 500,
    heartbeatIntervalMs: 500,
    heartbeatTimeoutMs: 5_000,
    ...options,
  });
  return { bridge, discovery };
}

test('PC bridge discovers, pairs, streams, takes over approval, reconnects and revokes', { timeout: 20_000 }, async () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'dsh-device-bridge-integration-'));
  const fake = await startFakeDevice();
  const discovery = new DiscoveryClient({
    targets: [{ host: '127.0.0.1', port: fake.udpPort }],
    timeoutMs: 300,
    log: { warn() {} },
  });
  const agent = {
    id: 'session-1',
    status: 'running',
    session: { id: 'session-1', seq: 0, title: 'Integration task', header: { cwd: '/workspace' } },
    cancelArgs: null,
    cancel(cause, options) {
      this.cancelArgs = { cause, options };
    },
  };
  const ctx = {
    get(name) {
      if (name === 'agents') return { roots: () => [agent] };
      if (name === 'sessionTitle') return { get: (session) => session.title };
      return undefined;
    },
  };
  const log = { info() {}, warn() {} };
  const bridge = new DeviceBridge({
    ctx,
    dataDir: dir,
    discovery,
    adminPort: 0,
    pcName: 'Test PC',
    log,
    reconnectIntervalMs: 20,
    searchTimeoutMs: 300,
    pairTimeoutMs: 1_500,
    authTimeoutMs: 800,
    heartbeatIntervalMs: 100,
    heartbeatTimeoutMs: 1_200,
  });
  let desktopApprovals = 0;
  const desktopNext = () => {
    desktopApprovals += 1;
    return Promise.resolve('desktop');
  };
  try {
    bridge.seedAgents([agent]);
    await bridge.start();

    const found = await bridge.searchDevices({ timeoutMs: 400 });
    assert.equal(found.length, 1);
    assert.equal(found[0].deviceId, 'device-1');
    assert.equal(found[0].pairingOpen, true);
    assert.equal(bridge.adminState().discovered[0].canPair, true);

    const job = bridge.startPairing('device-1');
    assert.equal(job.deviceId, 'device-1');
    await waitFor(() => bridge.isDeviceConnected());
    assert.equal(bridge.pairing.publicDevice().id, 'device-1');
    assert.equal(fake.state.paired, true);
    assert.ok(bridge.pairing.getToken());
    await waitFor(() => fake.messages.some((message) => message.type === 'welcome'));
    await waitFor(() => fake.messages.some((message) => message.type === 'reset'));
    const initialReset = fake.messages.find((message) => message.type === 'reset');
    assert.equal(initialReset.v, PROTOCOL_VERSION);
    assert.equal(initialReset.turn, null);
    assert.equal(initialReset.session.title, 'Integration task');
    assert.equal(initialReset.pageCount, 0);
    assert.equal(initialReset.latestPage, null);
    assert.match(initialReset.binding, /^[a-f0-9]{32}$/);
    const welcome = fake.messages.find((message) => message.type === 'welcome');
    assert.equal(welcome.protocol, `dsh-device-bridge/${PROTOCOL_VERSION}`);

    const base = Date.now();
    bridge.observeSessionEvent(agent.session, {
      seq: 1,
      time: base,
      type: 'user/message',
      data: { role: 'user', source: { kind: 'user' }, content: [{ type: 'text', text: 'Run the tests' }] },
    });
    bridge.observeSessionEvent(agent.session, sessionEvent('turn/start', { turn: 1 }, 2, base + 1));
    await waitFor(() => fake.messages.some((message) => message.type === 'reset' && message.turn === 1));
    const reset = fake.messages.filter((message) => message.type === 'reset' && message.turn === 1).at(-1);
    assert.equal(reset.session.title, 'Integration task');
    assert.equal(reset.pageCount, 1);
    assert.equal(reset.latestPage, 0);
    assert.match(reset.binding, /^[a-f0-9]{32}$/);
    bridge.observeSessionEvent(agent.session, sessionEvent('step/start', { turn: 1, step: 1 }, 3, base + 10));
    await waitFor(() => updateWithOp(fake.messages, (op) => op.op === 'upsert_step'
      && op.step?.id === 'think:1:1' && op.step.state === 'running'));
    bridge.observeSessionEvent(agent.session, assistantEvent(1, 1, 4, base + 1_010, [
      { type: 'reasoning', text: 'hidden' },
      { type: 'tool-call', id: 'call-1', name: 'pwsh', arguments: '{"command":"npm test"}' },
    ]));
    bridge.observeSessionEvent(agent.session, toolCallEvent(1, 1, 5, base + 1_100, 'call-1', 'pwsh', {
      command: 'npm test',
      description: 'Run the tests',
      workdir: '/workspace',
    }));
    await waitFor(() => updateWithOp(fake.messages, (op) => op.op === 'upsert_step' && op.step?.id === 'tool:call-1'));
    const commandFrame = updateWithOp(fake.messages, (op) => op.op === 'upsert_step' && op.step?.id === 'tool:call-1');
    const commandStep = commandFrame.ops.find((op) => op.op === 'upsert_step' && op.step?.id === 'tool:call-1').step;
    assert.equal(commandStep.label, '运行命令');
    assert.equal(commandStep.state, 'running');
    assert.equal(commandStep.detail, 'Run the tests');
    assert.equal(commandStep.page, 0);
    assert.equal('text' in commandStep, false, 'the device must not receive command text');
    assert.equal(JSON.stringify(commandFrame).includes('npm test'), false);

    const firstPage = await fetchPage(fake.current(), reset.binding, 1, 0);
    assert.equal(firstPage.begin.pageCount, 1);
    assert.equal(firstPage.begin.latestPage, 0);
    assert.ok(firstPage.end);
    assert.ok(firstPage.parts >= 1);
    assert.deepEqual(firstPage.items[0], { kind: 'text', role: 'user', text: 'Run the tests' });
    const pageToolStep = firstPage.items.find((item) => item.kind === 'step' && item.id === 'tool:call-1');
    assert.equal(pageToolStep.detail, 'Run the tests');
    assert.equal(JSON.stringify(firstPage.items).includes('npm test'), false);

    const firstApproval = bridge.handleApproval({
      agent,
      toolName: 'pwsh',
      callId: 'call-1',
      reason: 'test approval',
      signal: new AbortController().signal,
    }, desktopNext);
    await waitFor(() => updateWithOp(fake.messages, (op) => op.op === 'open_approval'));
    const promptFrame = updateWithOp(fake.messages, (op) => op.op === 'open_approval');
    const prompt = promptFrame.ops.find((op) => op.op === 'open_approval').approval;
    assert.equal(prompt.tool, 'pwsh');
    assert.equal(prompt.text, 'npm test');
    assert.equal(prompt.reason, 'test approval');
    assert.equal(prompt.scope, 'once');
    assert.equal(desktopApprovals, 0);
    fake.send({ v: PROTOCOL_VERSION, type: 'approval', id: prompt.id, decision: 'allow' });
    assert.equal(await firstApproval, 'allowed-once');
    assert.equal(desktopApprovals, 0);
    await waitFor(() => updateWithOp(fake.messages, (op) => op.op === 'close_approval' && op.id === prompt.id));

    fake.send({ v: PROTOCOL_VERSION, type: 'stop', binding: reset.binding, requestId: 'stop-1' });
    await waitFor(() => fake.messages.some((message) => message.type === 'ack' && message.for === 'stop'));
    const ack = fake.messages.find((message) => message.type === 'ack' && message.for === 'stop');
    assert.equal(ack.ok, true);
    assert.deepEqual(agent.cancelArgs, { cause: { kind: 'user' }, options: { keepInbox: true } });

    bridge.observeSessionEvent(agent.session, toolCallEvent(1, 1, 6, base + 2_000, 'call-2', 'pwsh', {
      command: 'git status',
      workdir: '/workspace',
    }));
    const secondApproval = bridge.handleApproval({
      agent,
      toolName: 'pwsh',
      callId: 'call-2',
      reason: 'second approval',
      signal: new AbortController().signal,
    }, desktopNext);
    await waitFor(() => updateWithOp(fake.messages, (op) => op.op === 'open_approval' && op.approval?.text === 'git status'));
    fake.dropCurrent();
    assert.equal(await secondApproval, 'desktop');
    assert.equal(desktopApprovals, 1);

    await waitFor(() => fake.connections.length >= 2);
    await waitFor(() => bridge.isDeviceConnected());
    const reconnected = fake.connections.at(-1);
    await waitFor(() => reconnected.messages.some((message) => message.type === 'welcome'));
    await waitFor(() => reconnected.messages.some((message) => message.type === 'reset' && message.turn === 1));
    const reconnectedReset = reconnected.messages.filter((message) => message.type === 'reset' && message.turn === 1).at(-1);
    assert.equal(reconnectedReset.pageCount, 1);
    const reconnectedPage = await fetchPage(reconnected, reconnectedReset.binding, 1, 0);
    assert.ok(reconnectedPage.items.some((item) => item.kind === 'step' && item.id === 'tool:call-1'));
    assert.deepEqual(reconnectedPage.items[0], { kind: 'text', role: 'user', text: 'Run the tests' });
    assert.equal(fake.state.paired, true);

    const local = bridge.adminState().device;
    assert.equal(local.connected, true);
    assert.equal(local.status, 'connected');
    assert.equal(local.info.id, 'device-1');

    const connectionsBeforeUnpair = fake.connections.length;
    const unpair = await bridge.unpairDevice({ timeoutMs: 500 });
    assert.equal(unpair.ok, true);
    assert.equal(bridge.pairing.device, null);
    await waitFor(() => !bridge.isDeviceConnected());
    assert.equal(bridge.adminState().device.paired, false);
    assert.equal(bridge.adminState().device.status, 'unpaired');
    assert.equal(bridge.adminState().unpairInProgress, false);
    assert.equal(fake.state.paired, false);
    assert.equal(fake.messages.some((message) => message.type === 'unpair'), true);
    assert.match(fs.readFileSync(bridge.pairing.file, 'utf8'), /"device":\s*null/);
    await new Promise((resolve) => setTimeout(resolve, 300));
    assert.equal(fake.connections.length, connectionsBeforeUnpair, 'successful unpair must stop automatic reconnect');
  } finally {
    await bridge.close();
    await fake.close();
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('the newest turn is served as pages, reset per turn and fetched again after reconnect', { timeout: 20_000 }, async () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'dsh-device-bridge-transcript-'));
  const fake = await startFakeDevice();
  const { bridge } = makeTestBridge(dir, fake, {
    reconnectIntervalMs: 20,
    authTimeoutMs: 600,
    heartbeatIntervalMs: 500,
  });
  try {
    const token = randomBytes(32).toString('base64url');
    fake.state.paired = true;
    fake.state.token = token;
    fake.state.pairingOpen = false;
    bridge.pairing.recordDevice({
      id: fake.state.deviceId,
      name: fake.state.deviceName,
      token,
      host: '127.0.0.1',
      port: fake.state.tcpPort,
    });
    const agent = {
      id: 'session-transcript',
      status: 'running',
      session: {
        id: 'session-transcript',
        seq: 0,
        title: 'Transcript task',
        header: { cwd: '/workspace' },
      },
      cancel() {},
    };
    bridge.seedAgents([agent]);
    await bridge.start();
    await waitFor(() => bridge.isDeviceConnected());
    await waitFor(() => fake.connections.at(-1).messages.some((message) => message.type === 'welcome'));

    const base = Date.now();
    const prompt = 'Read the project readme and explain it';
    const finalAnswer = `第一轮最终答案\n${'第二行内容'.repeat(2_000)}`;
    // Mirrors the real DSH order: the inbox splice announces the prompt just
    // before turn/start, and user/message repeats it afterwards.
    bridge.observeSessionEvent(agent.session, {
      seq: 1,
      time: base,
      type: 'agent/inbox/spliced',
      data: {
        target: 'next-turn',
        inserted: [{
          id: 'prompt-1',
          role: 'user',
          source: { kind: 'user' },
          content: [{ type: 'text', text: prompt }],
        }],
      },
    });
    bridge.observeSessionEvent(agent.session, sessionEvent('turn/start', { turn: 1 }, 2, base + 1));
    await waitFor(() => fake.messages.some((message) => message.type === 'reset' && message.turn === 1));
    const reset = fake.messages.filter((message) => message.type === 'reset' && message.turn === 1).at(-1);
    assert.equal(reset.pageCount, 1);
    assert.equal(reset.latestPage, 0);
    bridge.observeSessionEvent(agent.session, {
      seq: 3,
      time: base + 2,
      type: 'user/message',
      data: {
        id: 'prompt-1',
        role: 'user',
        source: { kind: 'user' },
        content: [{ type: 'text', text: prompt }],
      },
    });
    assert.equal(bridge.mirror.getView().pageCount, 1, 'the duplicate user/message must not add another prompt');

    bridge.observeSessionEvent(agent.session, sessionEvent('step/start', { turn: 1, step: 1 }, 4, base + 10));
    bridge.observeSessionEvent(agent.session, assistantEvent(1, 1, 5, base + 1_010, [
      { type: 'reasoning', text: 'hidden' },
      { type: 'text', text: 'Checking README.' },
      { type: 'tool-call', id: 'read-1', name: 'read', arguments: '{"path":"README.md"}' },
    ]));
    bridge.observeSessionEvent(agent.session, toolCallEvent(1, 1, 6, base + 1_100, 'read-1', 'read', {
      path: 'README.md',
    }));
    bridge.observeSessionEvent(agent.session, toolResultEvent(1, 1, 7, base + 2_100, 'read-1', {
      text: 'file content that must not reach the device',
    }));
    bridge.observeSessionEvent(agent.session, sessionEvent('step/end', { turn: 1, step: 1 }, 8, base + 2_200));
    bridge.observeSessionEvent(agent.session, sessionEvent('step/start', { turn: 1, step: 2 }, 9, base + 2_300));
    bridge.observeSessionEvent(agent.session, assistantEvent(1, 2, 10, base + 3_300, [
      { type: 'reasoning', text: 'finishing' },
      { type: 'text', text: finalAnswer },
    ]));
    bridge.observeSessionEvent(agent.session, sessionEvent('step/end', { turn: 1, step: 2 }, 11, base + 3_400));
    bridge.observeSessionEvent(agent.session, sessionEvent('turn/end', {
      turn: 1,
      reason: { kind: 'completed' },
    }, 12, base + 3_500));

    await waitFor(() => fake.messages.some((message) => (
      message.type === 'view_meta' && message.turn === 1 && message.pageCount > 1
    )));
    const finalMeta = fake.messages.filter((message) => message.type === 'view_meta' && message.turn === 1).at(-1);
    assert.ok(finalMeta.changedPages.length > 1, 'the large final answer is a suffix of new pages');
    assert.equal(finalMeta.changedPages[0], 1);

    let view = bridge.mirror.getView();
    assert.equal(view.turn, 1);
    assert.deepEqual(view.steps.map((step) => step.label), ['思考', '读取文件', '思考']);
    assert.equal(view.finalAnswer.text, finalAnswer);
    assert.ok(updateWithOp(fake.messages, (op) => op.op === 'upsert_step' && op.step.label === '读取文件'));

    const firstConnection = fake.current();
    const firstPage = await fetchPage(firstConnection, reset.binding, 1, 0);
    assert.deepEqual(firstPage.items[0], { kind: 'text', role: 'user', text: prompt });
    assert.deepEqual(firstPage.items.filter((item) => item.kind === 'step').map((item) => item.label), ['思考', '读取文件', '思考']);
    assert.equal(JSON.stringify(firstPage.items).includes('README.md'), false);

    const answerPages = [];
    for (let page = 1; page < finalMeta.pageCount; page += 1) {
      const fetched = await fetchPage(firstConnection, reset.binding, 1, page);
      answerPages.push(...fetched.items);
    }
    assert.ok(answerPages.length > 1);
    assert.equal(answerPages.map((item) => item.text).join(''), finalAnswer);
    assert.equal(answerPages.every((item) => item.kind === 'text' && item.role === 'answer'), true);
    assert.equal(JSON.stringify(fake.messages).includes('file content that must not reach the device'), false);

    // Invalid and stale page requests are rejected without corrupting the view.
    const errorStart = firstConnection.messages.length;
    firstConnection.send({
      v: PROTOCOL_VERSION,
      type: 'page_request',
      binding: reset.binding,
      turn: 1,
      page: 999,
    });
    await waitFor(() => firstConnection.messages.slice(errorStart).some((message) => (
      message.type === 'page_error' && message.code === 'invalid_page'
    )));

    bridge.observeSessionEvent(agent.session, sessionEvent('turn/start', { turn: 2 }, 13, base + 4_000));
    await waitFor(() => fake.messages.some((message) => message.type === 'reset' && message.turn === 2));
    view = bridge.mirror.getView();
    assert.equal(view.turn, 2);
    assert.deepEqual(view.steps, []);
    assert.equal(view.finalAnswer, null);

    bridge.observeSessionEvent(agent.session, sessionEvent('step/start', { turn: 2, step: 1 }, 14, base + 4_010));
    bridge.observeSessionEvent(agent.session, assistantEvent(2, 1, 15, base + 5_010, [
      { type: 'text', text: '第二轮最终答案' },
    ]));
    bridge.observeSessionEvent(agent.session, sessionEvent('step/end', { turn: 2, step: 1 }, 16, base + 5_020));
    bridge.observeSessionEvent(agent.session, sessionEvent('turn/end', {
      turn: 2,
      reason: { kind: 'completed' },
    }, 17, base + 5_030));
    await waitFor(() => fake.messages.some((message) => (
      message.type === 'view_meta' && message.turn === 2 && message.pageCount >= 2
    )));
    const secondReset = fake.messages.filter((message) => message.type === 'reset' && message.turn === 2).at(-1);
    assert.equal(secondReset.pageCount, 0);
    const secondMeta = fake.messages.filter((message) => message.type === 'view_meta' && message.turn === 2).at(-1);
    assert.equal(secondMeta.latestPage, 1);
    const secondPage = await fetchPage(fake.current(), secondReset.binding, 2, 1);
    assert.deepEqual(secondPage.items, [{ kind: 'text', role: 'answer', text: '第二轮最终答案' }]);

    const staleStart = fake.current().messages.length;
    fake.current().send({
      v: PROTOCOL_VERSION,
      type: 'page_request',
      binding: reset.binding,
      turn: 1,
      page: 0,
    });
    await waitFor(() => fake.current().messages.slice(staleStart).some((message) => (
      message.type === 'page_error' && message.code === 'stale_view'
    )));

    const connectionsBeforeReconnect = fake.connections.length;
    fake.dropCurrent();
    await waitFor(() => fake.connections.length >= connectionsBeforeReconnect + 1);
    await waitFor(() => bridge.isDeviceConnected());
    const reconnected = fake.connections.at(-1);
    await waitFor(() => reconnected.messages.some((message) => message.type === 'reset' && message.turn === 2));
    const reconnectedReset = reconnected.messages.filter((message) => message.type === 'reset' && message.turn === 2).at(-1);
    assert.equal(reconnectedReset.pageCount, 2);
    const reconnectedAnswer = await fetchPage(reconnected, reconnectedReset.binding, 2, 1);
    assert.deepEqual(reconnectedAnswer.items, [{ kind: 'text', role: 'answer', text: '第二轮最终答案' }]);
    assert.equal(JSON.stringify(reconnected.messages).includes('第一轮最终答案'), false);
  } finally {
    await bridge.close();
    await fake.close();
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('large step pages are transferred in multiple frames and older step pages are fetched on demand', { timeout: 20_000 }, async () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'dsh-device-bridge-pages-'));
  const fake = await startFakeDevice();
  const { bridge } = makeTestBridge(dir, fake, {
    authTimeoutMs: 600,
    heartbeatIntervalMs: 500,
  });
  try {
    const token = randomBytes(32).toString('base64url');
    fake.state.paired = true;
    fake.state.token = token;
    fake.state.pairingOpen = false;
    bridge.pairing.recordDevice({
      id: fake.state.deviceId,
      name: fake.state.deviceName,
      token,
      host: '127.0.0.1',
      port: fake.state.tcpPort,
    });
    const agent = {
      id: 'session-pages',
      status: 'running',
      session: { id: 'session-pages', seq: 0, title: 'Paged task', header: { cwd: '/workspace' } },
      cancel() {},
    };
    bridge.seedAgents([agent]);
    await bridge.start();
    await waitFor(() => bridge.isDeviceConnected());
    await waitFor(() => fake.connections.at(-1).messages.some((message) => message.type === 'welcome'));
    const base = Date.now();
    bridge.observeSessionEvent(agent.session, sessionEvent('turn/start', { turn: 1 }, 1, base));
    await waitFor(() => fake.messages.some((message) => message.type === 'reset' && message.turn === 1));
    const reset = fake.messages.filter((message) => message.type === 'reset' && message.turn === 1).at(-1);
    for (let index = 0; index < 130; index += 1) {
      bridge.observeSessionEvent(agent.session, toolCallEvent(
        1,
        1,
        index + 2,
        base + index + 1,
        `c${index}`,
        'pwsh',
        { command: `command ${index}` },
      ));
    }
    await waitFor(() => fake.messages.some((message) => (
      message.type === 'view_meta' && message.turn === 1 && message.pageCount === 2
    )));
    const meta = fake.messages.filter((message) => message.type === 'view_meta' && message.turn === 1).at(-1);
    assert.deepEqual(meta.changedPages, [1]);

    const connection = fake.current();
    const page0 = await fetchPage(connection, reset.binding, 1, 0);
    assert.equal(page0.items.length, 128);
    assert.ok(page0.parts > 1, 'a full step page needs several bounded frames');
    assert.equal(page0.items[0].id, 'tool:c0');
    assert.equal(page0.items[127].id, 'tool:c127');
    assert.equal(page0.items[0].page, 0);

    const page1 = await fetchPage(connection, reset.binding, 1, 1);
    assert.deepEqual(page1.items.map((item) => item.id), ['tool:c128', 'tool:c129']);
    assert.deepEqual(page1.items.map((item) => item.page), [1, 1]);
    assert.equal(bridge.mirror.getView().pageCount, 2);
    assert.equal(fake.messages.some((message) => message.type === 'update' && message.ops.some((op) => (
      op.op === 'remove_step' || op.op === 'set_omitted_steps'
    ))), false);
  } finally {
    await bridge.close();
    await fake.close();
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('remote unpair can use a temporary connection, is idempotent and falls back to the saved address', { timeout: 15_000 }, async () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'dsh-device-bridge-unpair-temp-'));
  const fake = await startFakeDevice({ closeAfterUnpair: true });
  const { bridge } = makeTestBridge(dir, fake, { autoReconnect: false });
  try {
    const token = randomBytes(32).toString('base64url');
    fake.state.paired = true;
    fake.state.token = token;
    fake.state.pairingOpen = false;
    bridge.pairing.recordDevice({
      id: fake.state.deviceId,
      name: fake.state.deviceName,
      token,
      host: '127.0.0.1',
      port: fake.state.tcpPort,
    });
    await bridge.start();

    const first = await bridge.unpairDevice({ timeoutMs: 500 });
    assert.equal(first.ok, true);
    assert.equal(bridge.pairing.device, null);
    assert.equal(fake.state.paired, false);
    assert.equal(fake.connections.length, 1);
    assert.equal(fake.connections[0].messages[0].type, 'unpair');
    assert.equal(fake.connections[0].messages.some((message) => message.type === 'pair' || message.type === 'auth'), false);

    // A second local record points at a device that is already unpaired and
    // no longer answers UDP. Idempotent ok:true and saved-endpoint TCP fallback
    // must still let the PC clear its local record.
    fake.behavior.udpEnabled = false;
    bridge.pairing.recordDevice({
      id: fake.state.deviceId,
      name: fake.state.deviceName,
      token: randomBytes(32).toString('base64url'),
      host: '127.0.0.1',
      port: fake.state.tcpPort,
    });
    const second = await bridge.unpairDevice({ timeoutMs: 500 });
    assert.equal(second.ok, true);
    assert.equal(bridge.pairing.device, null);
    assert.equal(fake.connections.length, 2);
    assert.equal(fake.connections[1].messages[0].type, 'unpair');
    assert.match(fs.readFileSync(bridge.pairing.file, 'utf8'), /"device":\s*null/);
  } finally {
    await bridge.close();
    await fake.close();
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('remote unpair failures keep the local pairing; timeout, unsupported firmware, offline and retry are distinct', { timeout: 15_000 }, async () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'dsh-device-bridge-unpair-fail-'));
  const fake = await startFakeDevice({ unpairMode: 'auth_failed' });
  const { bridge } = makeTestBridge(dir, fake, { autoReconnect: false });
  try {
    const token = randomBytes(32).toString('base64url');
    fake.state.paired = true;
    fake.state.token = token;
    bridge.pairing.recordDevice({
      id: fake.state.deviceId,
      name: fake.state.deviceName,
      token,
      host: '127.0.0.1',
      port: fake.state.tcpPort,
    });
    await bridge.start();
    const recordFile = bridge.pairing.file;

    await assert.rejects(
      () => bridge.unpairDevice({ timeoutMs: 500 }),
      (error) => error.code === 'auth_failed' && /token/.test(error.message),
    );
    assert.equal(bridge.pairing.device.id, 'device-1');
    assert.match(fs.readFileSync(recordFile, 'utf8'), /"id":\s*"device-1"/);
    assert.match(bridge.adminState().lastUnpairError, /token/);

    fake.behavior.unpairMode = 'timeout';
    await assert.rejects(
      () => bridge.unpairDevice({ timeoutMs: 80 }),
      (error) => error.code === 'unpair_timeout',
    );
    assert.equal(bridge.pairing.device.id, 'device-1');

    fake.behavior.unpairMode = 'unsupported';
    await assert.rejects(
      () => bridge.unpairDevice({ timeoutMs: 500 }),
      (error) => error.code === 'unsupported_type' && /unpair/.test(error.message) && /未删除/.test(error.message),
    );
    assert.equal(bridge.pairing.device.id, 'device-1');

    fake.behavior.udpEnabled = false;
    fake.behavior.tcpEnabled = false;
    let offlineError;
    await assert.rejects(
      () => bridge.unpairDevice({ timeoutMs: 300 }),
      (error) => {
        offlineError = error;
        return error instanceof Error;
      },
    );
    assert.ok(offlineError.code);
    assert.equal(bridge.pairing.device.id, 'device-1');
    assert.equal(bridge.adminState().unpairInProgress, false);

    fake.behavior.udpEnabled = true;
    fake.behavior.tcpEnabled = true;
    fake.behavior.unpairMode = 'ok';
    const retried = await bridge.unpairDevice({ timeoutMs: 500 });
    assert.equal(retried.ok, true);
    assert.equal(bridge.pairing.device, null);
  } finally {
    await bridge.close();
    await fake.close();
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('offline devices keep background reconnecting and reconnect by token when they return', { timeout: 15_000 }, async () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'dsh-device-bridge-offline-'));
  const fake = await startFakeDevice();
  fake.behavior.udpEnabled = false;
  fake.behavior.tcpEnabled = false;
  const { bridge } = makeTestBridge(dir, fake, {
    reconnectIntervalMs: 20,
    authTimeoutMs: 400,
  });
  try {
    const token = randomBytes(32).toString('base64url');
    fake.state.paired = true;
    fake.state.token = token;
    fake.state.pairingOpen = false;
    bridge.pairing.recordDevice({
      id: fake.state.deviceId,
      name: fake.state.deviceName,
      token,
      host: '127.0.0.1',
      port: fake.state.tcpPort,
    });
    await bridge.start();
    await new Promise((resolve) => setTimeout(resolve, 300));
    let state = bridge.adminState();
    assert.equal(state.device.paired, true);
    assert.equal(state.device.status, 'searching');
    assert.equal(state.device.needsRepair, false);
    assert.equal(state.device.connected, false);
    assert.equal(fake.connections.length, 0);

    fake.behavior.udpEnabled = true;
    fake.behavior.tcpEnabled = true;
    await waitFor(() => bridge.isDeviceConnected(), 4000);
    state = bridge.adminState();
    assert.equal(state.device.status, 'connected');
    assert.equal(state.device.needsRepair, false);
    assert.equal(fake.connections.length, 1);
    await waitFor(() => fake.connections[0].messages.some((message) => message.type === 'auth'));
  } finally {
    await bridge.close();
    await fake.close();
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('pairingOpen:false is reported as a normal unavailable state, not a protocol error', { timeout: 10_000 }, async () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'dsh-device-bridge-pairing-closed-'));
  const fake = await startFakeDevice();
  fake.state.pairingOpen = false;
  const { bridge } = makeTestBridge(dir, fake, { autoReconnect: false });
  try {
    await bridge.start();
    const found = await bridge.searchDevices({ timeoutMs: 300 });
    assert.equal(found.length, 1);
    assert.equal(found[0].pairingOpen, false);
    assert.equal(bridge.adminState().discovered[0].canPair, false);
    assert.throws(
      () => bridge.startPairing('device-1'),
      (error) => error.code === 'device_not_pairing' && /not currently open/.test(error.message),
    );
    assert.equal(bridge.adminState().lastPairError, null);
    assert.equal(bridge.adminState().discovery.error, null);

    fake.state.pairingOpen = true;
    await bridge.searchDevices({ timeoutMs: 300 });
    assert.equal(bridge.adminState().discovered[0].canPair, true);
  } finally {
    await bridge.close();
    await fake.close();
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('the device test button simulates a full turn, uses the prompt queue and restores the real focus', { timeout: 30_000 }, async () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'dsh-device-bridge-device-test-'));
  const fake = await startFakeDevice({ features: ['user-question-options'] });
  const { bridge } = makeTestBridge(dir, fake, {
    autoReconnect: false,
    authTimeoutMs: 600,
    heartbeatIntervalMs: 5_000,
    testDelayScale: 0,
  });
  const realA = {
    id: 'session-real-a',
    status: 'idle',
    session: { id: 'session-real-a', seq: 0, title: 'Real Session A', header: { cwd: '/real-a' } },
    cancel() {},
  };
  const realB = {
    id: 'session-real-b',
    status: 'idle',
    session: { id: 'session-real-b', seq: 0, title: 'Real Session B', header: { cwd: '/real-b' } },
    cancel() {},
  };
  try {
    bridge.seedAgents([realA, realB]);
    bridge.mirror.setFocusedSession('session-real-a');
    await bridge.start();
    assert.equal(bridge.adminState().test.canStart, false);
    assert.throws(() => bridge.startDeviceTest(), (error) => error.code === 'not_connected');
    await bridge.searchDevices({ timeoutMs: 300 });
    bridge.startPairing('device-1');
    await waitFor(() => bridge.isDeviceConnected());
    await waitFor(() => fake.messages.some((message) => message.type === 'reset'));
    assert.equal(bridge.mirror.getCurrentId(), 'session-real-a');
    assert.equal(bridge.adminState().test.active, false);
    assert.equal(bridge.adminState().test.canStart, true);

    const started = bridge.startDeviceTest();
    assert.equal(started.test.active, true);
    assert.equal(started.test.canStart, false);
    assert.equal(started.test.questionSupported, true);
    assert.throws(() => bridge.startDeviceTest(), (error) => error.code === 'test_in_progress');
    const testId = bridge.testRun.id;
    assert.equal(bridge.mirror.getCurrentId(), testId);

    await waitFor(() => updateWithOp(fake.messages, (op) => op.op === 'open_approval'));
    const approvalFrame = updateWithOp(fake.messages, (op) => op.op === 'open_approval');
    const approvalPrompt = approvalFrame.ops.find((op) => op.op === 'open_approval').approval;
    assert.equal(approvalPrompt.tool, 'pwsh');
    assert.match(approvalPrompt.text, /device-test-approval/);
    assert.match(approvalPrompt.reason, /设备测试/);

    // A real DSH focus report during the test is deferred until the test ends.
    const focusResponse = await bridge.handleFocusRequest(new Request('http://127.0.0.1/api/dsh-device-bridge/focus', {
      method: 'POST',
      headers: { 'content-type': 'application/json' },
      body: JSON.stringify({ sessionId: 'session-real-b' }),
    }));
    assert.equal(focusResponse.status, 204);
    assert.equal(bridge.mirror.getCurrentId(), testId);

    fake.send({ v: PROTOCOL_VERSION, type: 'approval', id: approvalPrompt.id, decision: 'deny' });
    await waitFor(() => updateWithOp(fake.messages, (op) => op.op === 'open_question'));
    const questionFrame = updateWithOp(fake.messages, (op) => op.op === 'open_question');
    const questionPrompt = questionFrame.ops.find((op) => op.op === 'open_question').question;
    assert.equal(questionPrompt.questions.length, 2);
    assert.equal(questionPrompt.questions[0].options[0].label, '继续测试');
    const answers = questionPrompt.questions.map((question) => ({
      id: question.id,
      selected: question.multiSelect
        ? question.options.slice(0, 2).map((option) => option.label)
        : [question.options[0].label],
    }));
    fake.send({ v: PROTOCOL_VERSION, type: 'question_answer', id: questionPrompt.id, answers });

    await waitFor(() => bridge.adminState().test.phase === 'completed');
    const view = bridge.mirror.getView();
    assert.equal(view.session.title, DEVICE_TEST_SESSION_TITLE);
    assert.equal(view.turn, 1);
    assert.ok(view.pageCount >= 3);
    assert.ok(view.steps.length >= DEVICE_TEST_FILLER_STEPS + 5);
    assert.equal(view.steps.find((step) => step.id === 'tool:device-test-approval').state, 'failed');
    assert.deepEqual(view.steps.find((step) => step.id === 'tool:device-test-write').diff, { added: 3, removed: 0 });
    assert.equal(view.steps.find((step) => step.id === 'tool:device-test-write-failed').diff, undefined);
    assert.ok(view.steps.some((step) => step.state === 'cancelled'));
    assert.ok(view.finalAnswer.text.includes('权限审批结果：拒绝'));
    assert.ok(view.finalAnswer.text.includes('回答摘要：问题 1：继续测试；问题 2：步骤与耗时、行数统计'));

    // The reduced step list still goes through the normal update path, and the
    // final answer still adds its own pages.
    await waitFor(() => {
      const fillerIds = new Set();
      for (const message of fake.messages) {
        if (message.type !== 'update') continue;
        for (const op of message.ops) {
          if (op.op === 'upsert_step'
            && typeof op.step?.id === 'string'
            && op.step.id.startsWith('tool:device-test-filler-')) {
            fillerIds.add(op.step.id);
          }
        }
      }
      return fillerIds.size >= DEVICE_TEST_FILLER_STEPS;
    });
    await waitFor(() => fake.messages.some((message) => (
      message.type === 'view_meta' && message.pageCount >= 3
    )));

    const page = await fetchPage(fake.current(), view.binding, 1, 0);
    assert.ok(page.items.some((item) => item.kind === 'text' && item.role === 'user' && item.text.includes('测试按键')));
    assert.ok(page.items.some((item) => item.kind === 'step' && item.id === 'tool:device-test-write' && item.diff?.added === 3));
    await waitFor(() => updateWithOp(fake.messages, (op) => (
      op.op === 'close_approval' && op.id === approvalPrompt.id
      && op.outcome === 'denied'
    )));
    await waitFor(() => updateWithOp(fake.messages, (op) => (
      op.op === 'close_question' && op.id === questionPrompt.id && op.outcome === 'answered'
    )));

    assert.equal(bridge.mirror.getCurrentId(), testId, 'focus report stayed deferred while the test was active');
    const stopped = bridge.stopDeviceTest();
    assert.equal(stopped.test.active, false);
    assert.equal(stopped.test.canStart, true);
    assert.equal(bridge.mirror.getCurrentId(), 'session-real-b');
    await waitFor(() => fake.messages.some((message) => (
      message.type === 'reset' && message.session?.title === 'Real Session B'
    )));
    assert.equal(bridge.mirror.sessions.has(testId), false);
  } finally {
    await bridge.close();
    await fake.close();
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('a device stop request ends an active simulated turn and restores focus', { timeout: 20_000 }, async () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'dsh-device-bridge-device-test-stop-'));
  const fake = await startFakeDevice({ features: ['user-question-options'] });
  const { bridge } = makeTestBridge(dir, fake, {
    autoReconnect: false,
    authTimeoutMs: 600,
    heartbeatIntervalMs: 5_000,
    testDelayScale: 0,
  });
  const real = {
    id: 'session-real-stop',
    status: 'idle',
    session: { id: 'session-real-stop', seq: 0, title: 'Real Before Stop', header: { cwd: '/real' } },
    cancel() {},
  };
  try {
    bridge.seedAgents([real]);
    bridge.mirror.setFocusedSession('session-real-stop');
    await bridge.start();
    await bridge.searchDevices({ timeoutMs: 300 });
    bridge.startPairing('device-1');
    await waitFor(() => bridge.isDeviceConnected());
    await waitFor(() => fake.messages.some((message) => message.type === 'reset'));
    bridge.startDeviceTest();
    await waitFor(() => updateWithOp(fake.messages, (op) => op.op === 'open_approval'));
    const testId = bridge.testRun.id;
    const binding = bridge.mirror.getCurrentBinding();
    fake.send({ v: PROTOCOL_VERSION, type: 'stop', binding, requestId: 'test-stop-1' });
    await waitFor(() => fake.messages.some((message) => (
      message.type === 'ack' && message.for === 'stop' && message.requestId === 'test-stop-1'
    )));
    const ack = fake.messages.find((message) => (
      message.type === 'ack' && message.for === 'stop' && message.requestId === 'test-stop-1'
    ));
    assert.equal(ack.ok, true);
    await waitFor(() => bridge.adminState().test.active === false);
    assert.equal(bridge.mirror.getCurrentId(), 'session-real-stop');
    assert.equal(bridge.mirror.sessions.has(testId), false);
    await waitFor(() => fake.messages.some((message) => (
      message.type === 'reset' && message.session?.title === 'Real Before Stop'
    )));
  } finally {
    await bridge.close();
    await fake.close();
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('a capable device takes over option questions and accepts a validated answer batch', { timeout: 20_000 }, async () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'dsh-device-bridge-questions-'));
  const fake = await startFakeDevice({ features: ['user-question-options'] });
  const { bridge } = makeTestBridge(dir, fake, {
    autoReconnect: false,
    authTimeoutMs: 600,
    heartbeatIntervalMs: 500,
  });
  const agent = {
    id: 'session-questions',
    status: 'running',
    session: { id: 'session-questions', seq: 0, title: 'Question task', header: { cwd: '/workspace' } },
    cancel() {},
  };
  try {
    bridge.seedAgents([agent]);
    await bridge.start();
    await bridge.searchDevices({ timeoutMs: 300 });
    bridge.startPairing('device-1');
    await waitFor(() => bridge.isDeviceConnected());
    await waitFor(() => fake.messages.some((message) => message.type === 'reset'));

    let desktopCalls = 0;
    const desktopNext = () => {
      desktopCalls += 1;
      return Promise.resolve({ answers: [] });
    };
    const questions = [
      {
        id: 'mode',
        header: 'Choose mode',
        question: 'Which path?',
        options: [
          { label: 'Fast', description: 'Do the quick path' },
          { label: 'Safe' },
        ],
      },
      {
        id: 'checks',
        question: 'Which checks?',
        multiSelect: true,
        options: [{ label: 'A' }, { label: 'B' }],
      },
    ];
    const request = {
      agent,
      wait: { callId: 'ask-1' },
      signal: new AbortController().signal,
      questions,
    };
    const pending = bridge.handleUserQuestion(request, desktopNext);
    await waitFor(() => updateWithOp(fake.messages, (op) => op.op === 'open_question'));
    const openFrame = updateWithOp(fake.messages, (op) => op.op === 'open_question');
    const prompt = openFrame.ops.find((op) => op.op === 'open_question').question;
    assert.equal(desktopCalls, 0);
    assert.match(prompt.id, /^uq_[a-f0-9]{32}$/);
    assert.equal(prompt.questions.length, 2);
    assert.equal(prompt.questions[0].header, 'Choose mode');
    assert.equal(prompt.questions[0].options[0].description, 'Do the quick path');
    assert.equal(prompt.questions[1].multiSelect, true);
    assert.equal(JSON.stringify(prompt).includes('custom'), false);
    assert.equal(JSON.stringify(prompt).includes('free-text'), false);

    // A reset while the prompt is active repeats the prompt in the same shape
    // used after a session/turn reset; only one blocking prompt is active.
    bridge.sendCurrentView();
    await waitFor(() => fake.messages.some((message) => (
      message.type === 'reset' && message.question?.id === prompt.id
    )));
    const questionReset = fake.messages.filter((message) => message.type === 'reset' && message.question?.id === prompt.id).at(-1);
    assert.equal(questionReset.approval, null);
    assert.equal(questionReset.question.questions[0].question, 'Which path?');

    fake.send({
      v: PROTOCOL_VERSION,
      type: 'question_answer',
      id: prompt.id,
      answers: [
        { id: 'mode', selected: ['Not offered'] },
        { id: 'checks', selected: ['B'] },
      ],
    });
    await waitFor(() => fake.messages.some((message) => (
      message.type === 'error' && message.code === 'invalid_question_answer'
    )));
    assert.equal(desktopCalls, 0);

    fake.send({
      v: PROTOCOL_VERSION,
      type: 'question_answer',
      id: prompt.id,
      answers: [
        { id: 'mode', selected: ['Fast'] },
        { id: 'checks', selected: ['B', 'A'] },
      ],
    });
    assert.deepEqual(await pending, {
      answers: [
        { id: 'mode', selected: ['Fast'] },
        { id: 'checks', selected: ['A', 'B'] },
      ],
    });
    assert.equal(desktopCalls, 0);
    await waitFor(() => updateWithOp(fake.messages, (op) => (
      op.op === 'close_question' && op.id === prompt.id && op.outcome === 'answered'
    )));

    const ineligible = bridge.handleUserQuestion({
      agent,
      wait: { callId: 'ask-2' },
      signal: new AbortController().signal,
      questions: [{ id: 'free', question: 'Type anything', options: [] }],
    }, desktopNext);
    assert.deepEqual(await ineligible, { answers: [] });
    assert.equal(desktopCalls, 1);
    assert.equal(fake.messages.filter((message) => message.type === 'update'
      && message.ops.some((op) => op.op === 'open_question')).length, 1);

    const timed = bridge.handleUserQuestion({
      agent,
      wait: { callId: 'ask-3', timed: true },
      signal: new AbortController().signal,
      questions: [{ id: 't', question: 'Timed?', options: [{ label: 'Yes' }] }],
    }, desktopNext);
    assert.deepEqual(await timed, { answers: [] });
    assert.equal(desktopCalls, 2);
  } finally {
    await bridge.close();
    await fake.close();
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('a device without the option-question feature leaves questions on the desktop chain', { timeout: 15_000 }, async () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'dsh-device-bridge-no-question-feature-'));
  const fake = await startFakeDevice();
  const { bridge } = makeTestBridge(dir, fake, {
    autoReconnect: false,
    authTimeoutMs: 600,
    heartbeatIntervalMs: 500,
  });
  const agent = {
    id: 'session-no-question-feature',
    status: 'running',
    session: { id: 'session-no-question-feature', seq: 0, title: 'Older device', header: { cwd: '/workspace' } },
    cancel() {},
  };
  try {
    bridge.seedAgents([agent]);
    await bridge.start();
    await bridge.searchDevices({ timeoutMs: 300 });
    bridge.startPairing('device-1');
    await waitFor(() => bridge.isDeviceConnected());
    await waitFor(() => fake.messages.some((message) => message.type === 'reset'));
    let desktopCalls = 0;
    const answer = { answers: [{ id: 'mode', selected: ['Yes'] }] };
    const desktopNext = () => {
      desktopCalls += 1;
      return Promise.resolve(answer);
    };
    const result = bridge.handleUserQuestion({
      agent,
      wait: { callId: 'ask-old' },
      signal: new AbortController().signal,
      questions: [{ id: 'mode', question: 'Proceed?', options: [{ label: 'Yes' }, { label: 'No' }] }],
    }, desktopNext);
    assert.deepEqual(await result, answer);
    assert.equal(desktopCalls, 1);
    assert.equal(fake.messages.some((message) => message.type === 'update'
      && message.ops.some((op) => op.op === 'open_question')), false);
  } finally {
    await bridge.close();
    await fake.close();
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('pair_result not_pairing is an ordinary pairing failure and a later pair can succeed', { timeout: 10_000 }, async () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'dsh-device-bridge-not-pairing-'));
  const fake = await startFakeDevice();
  fake.behavior.pairResult = 'not_pairing';
  const { bridge } = makeTestBridge(dir, fake, { autoReconnect: false });
  try {
    await bridge.start();
    await bridge.searchDevices({ timeoutMs: 300 });
    bridge.startPairing('device-1');
    await waitFor(() => bridge.adminState().pairingInProgress === null && bridge.adminState().lastPairError !== null);
    assert.match(bridge.adminState().lastPairError, /not_pairing/);
    assert.equal(bridge.adminState().device.paired, false);
    assert.equal(bridge.adminState().device.status, 'unpaired');
    assert.equal(bridge.adminState().discovery.error, null);

    fake.behavior.pairResult = 'ok';
    bridge.startPairing('device-1');
    await waitFor(() => bridge.isDeviceConnected());
    assert.equal(bridge.adminState().device.paired, true);
    assert.equal(bridge.adminState().lastPairError, null);
  } finally {
    await bridge.close();
    await fake.close();
    fs.rmSync(dir, { recursive: true, force: true });
  }
});
