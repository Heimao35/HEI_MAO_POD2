import test from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import net from 'node:net';
import { DeviceBridge } from '../lib/bridge.js';
import { encodeMessage, FrameParser, PROTOCOL_VERSION } from '../lib/frames.js';

function makeClient(port) {
  const parser = new FrameParser();
  const queue = [];
  const waiters = [];
  const socket = net.connect({ host: '127.0.0.1', port });
  const ready = new Promise((resolve, reject) => {
    socket.once('connect', resolve);
    socket.once('error', reject);
  });
  socket.on('data', (chunk) => {
    for (const message of parser.push(chunk)) {
      const index = waiters.findIndex((waiter) => waiter.predicate(message));
      if (index >= 0) {
        const waiter = waiters.splice(index, 1)[0];
        clearTimeout(waiter.timer);
        waiter.resolve(message);
      } else {
        queue.push(message);
      }
    }
  });
  return {
    ready,
    send(message) {
      socket.write(encodeMessage(message));
    },
    waitFor(predicate, timeoutMs = 3000) {
      const index = queue.findIndex(predicate);
      if (index >= 0) return Promise.resolve(queue.splice(index, 1)[0]);
      return new Promise((resolve, reject) => {
        const timer = setTimeout(() => {
          const position = waiters.findIndex((waiter) => waiter.resolve === resolve);
          if (position >= 0) waiters.splice(position, 1);
          reject(new Error('timed out waiting for bridge message'));
        }, timeoutMs);
        waiters.push({ predicate, resolve, timer });
      });
    },
    close() {
      socket.destroy();
    },
  };
}

function updateWithOp(client, predicate) {
  return client.waitFor((message) => message.type === 'update' && message.ops.some(predicate));
}

test('DeviceBridge pairs, publishes, takes over approval and delegates on disconnect', { timeout: 15_000 }, async () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'dsh-device-bridge-integration-'));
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
    host: '127.0.0.1',
    port: 0,
    adminPort: 0,
    serverName: 'test-pc',
    log,
  });
  try {
    bridge.seedAgents([agent]);
    await bridge.start();
    const code = bridge.pairing.pairing;
    assert.ok(code);

    const client = makeClient(bridge.server.actualPort);
    await client.ready;
    client.send({ v: PROTOCOL_VERSION, type: 'pair', deviceId: 'device-1', deviceName: 'Pod', code: code.code });
    const welcome = await client.waitFor((message) => message.type === 'welcome');
    assert.ok(welcome.token);
    const reset = await client.waitFor((message) => message.type === 'reset');
    assert.equal(reset.session.title, 'Integration task');
    assert.match(reset.binding, /^[a-f0-9]{32}$/);
    assert.equal(reset.runState, 'running');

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
    const commandUpdate = await updateWithOp(client, (op) => op.op === 'upsert_item' && op.item?.id === 'tool:call-1');
    const commandOp = commandUpdate.ops.find((op) => op.op === 'upsert_item' && op.item?.id === 'tool:call-1');
    assert.equal(commandOp.item.state, 'running');
    assert.equal(commandOp.item.text, 'npm test');

    let desktopApprovals = 0;
    const desktopNext = () => {
      desktopApprovals += 1;
      return Promise.resolve('desktop');
    };
    const controller = new AbortController();
    const approval = bridge.handleApproval({
      agent,
      toolName: 'pwsh',
      callId: 'call-1',
      reason: 'test approval',
      signal: controller.signal,
    }, desktopNext);
    const promptFrame = await updateWithOp(client, (op) => op.op === 'open_approval');
    const prompt = promptFrame.ops.find((op) => op.op === 'open_approval').approval;
    assert.equal(prompt.tool, 'pwsh');
    assert.equal(prompt.text, 'npm test');
    assert.equal(prompt.reason, 'test approval');
    assert.equal(prompt.scope, 'once');
    assert.equal(desktopApprovals, 0, 'desktop popup chain must not run while the device owns the approval');

    client.send({ v: PROTOCOL_VERSION, type: 'approval', id: prompt.id, decision: 'allow' });
    assert.equal(await approval, 'allowed-once');
    assert.equal(desktopApprovals, 0);
    const closeFrame = await updateWithOp(client, (op) => op.op === 'close_approval' && op.id === prompt.id);
    assert.equal(closeFrame.ops.find((op) => op.op === 'close_approval').outcome, 'allowed');

    client.send({ v: PROTOCOL_VERSION, type: 'stop', binding: reset.binding, requestId: 'stop-1' });
    const ack = await client.waitFor((message) => message.type === 'ack' && message.for === 'stop');
    assert.equal(ack.ok, true);
    assert.deepEqual(agent.cancelArgs, { cause: { kind: 'user' }, options: { keepInbox: true } });

    bridge.observeSessionEvent(agent.session, {
      seq: 3,
      type: 'tool/call',
      data: { callId: 'call-2', name: 'pwsh', arguments: { command: 'git status', workdir: '/workspace' } },
    });
    const second = bridge.handleApproval({
      agent,
      toolName: 'pwsh',
      callId: 'call-2',
      reason: 'second approval',
      signal: new AbortController().signal,
    }, desktopNext);
    await updateWithOp(client, (op) => op.op === 'open_approval');
    client.close();
    assert.equal(await second, 'desktop');
    assert.equal(desktopApprovals, 1, 'a disconnected device must hand pending approval to the normal chain');
  } finally {
    await bridge.close();
    fs.rmSync(dir, { recursive: true, force: true });
  }
});
