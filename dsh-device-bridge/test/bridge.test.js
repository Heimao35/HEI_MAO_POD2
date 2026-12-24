import test from 'node:test';
import assert from 'node:assert/strict';
import dgram from 'node:dgram';
import fs from 'node:fs';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';
import { DeviceBridge } from '../lib/bridge.js';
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

async function startFakeDevice() {
  const state = {
    deviceId: 'device-1',
    deviceName: 'HEI MAO POD',
    paired: false,
    token: null,
    pairingOpen: true,
    tcpPort: null,
  };
  const messages = [];
  const connections = [];
  const tcp = net.createServer((socket) => {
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
          });
        } else if (message.type === 'auth') {
          const ok = state.paired && message.token === state.token;
          conn.authenticated = ok;
          conn.send({
            v: PROTOCOL_VERSION,
            type: 'auth_result',
            ok,
            ...(ok ? {} : { reason: 'auth_failed' }),
          });
        } else if (message.type === 'ping') {
          conn.send({ v: PROTOCOL_VERSION, type: 'pong', t: message.t });
        }
      }
    });
    socket.on('error', () => {});
  });
  await new Promise((resolve) => tcp.listen(0, '127.0.0.1', resolve));
  state.tcpPort = tcp.address().port;

  const udp = dgram.createSocket('udp4');
  udp.on('message', (buffer, rinfo) => {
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
    const reset = fake.messages.filter((message) => message.type === 'reset').at(-1);
    assert.equal(reset.session.title, 'Integration task');
    assert.match(reset.binding, /^[a-f0-9]{32}$/);

    bridge.observeSessionEvent(agent.session, {
      seq: 1,
      type: 'user/message',
      data: { role: 'user', source: { kind: 'user' }, content: [{ type: 'text', text: 'Run the tests' }] },
    });
    bridge.observeSessionEvent(agent.session, {
      seq: 2,
      type: 'tool/call',
      data: { callId: 'call-1', name: 'pwsh', arguments: { command: 'npm test', workdir: '/workspace' } },
    });
    await waitFor(() => updateWithOp(fake.messages, (op) => op.op === 'upsert_item' && op.item?.id === 'tool:call-1'));
    const commandFrame = updateWithOp(fake.messages, (op) => op.op === 'upsert_item' && op.item?.id === 'tool:call-1');
    assert.equal(commandFrame.ops.find((op) => op.item?.id === 'tool:call-1').item.text, 'npm test');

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

    bridge.observeSessionEvent(agent.session, {
      seq: 3,
      type: 'tool/call',
      data: { callId: 'call-2', name: 'pwsh', arguments: { command: 'git status', workdir: '/workspace' } },
    });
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
    await waitFor(() => fake.connections.at(-1).messages.some((message) => message.type === 'welcome'));
    assert.equal(fake.state.paired, true);

    const local = bridge.adminState().device;
    assert.equal(local.connected, true);
    assert.equal(local.status, 'connected');
    assert.equal(local.info.id, 'device-1');

    bridge.revokeDevice();
    assert.equal(bridge.pairing.device, null);
    await waitFor(() => !bridge.isDeviceConnected());
    assert.equal(bridge.adminState().device.paired, false);
    assert.equal(bridge.adminState().device.status, 'unpaired');
  } finally {
    await bridge.close();
    await fake.close();
    fs.rmSync(dir, { recursive: true, force: true });
  }
});
