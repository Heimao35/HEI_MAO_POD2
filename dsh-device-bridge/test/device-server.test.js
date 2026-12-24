import test from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';
import { DeviceServer } from '../lib/device-server.js';
import { PairingStore } from '../lib/pairing.js';
import { encodeMessage, FrameParser, PROTOCOL_VERSION } from '../lib/frames.js';

function createClient(port) {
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
    socket,
    ready,
    send(message) {
      socket.write(encodeMessage(message));
    },
    waitFor(predicate, timeoutMs = 2000) {
      const index = queue.findIndex(predicate);
      if (index >= 0) return Promise.resolve(queue.splice(index, 1)[0]);
      return new Promise((resolve, reject) => {
        const timer = setTimeout(() => {
          const position = waiters.findIndex((waiter) => waiter.resolve === resolve);
          if (position >= 0) waiters.splice(position, 1);
          reject(new Error('timed out waiting for device message'));
        }, timeoutMs);
        waiters.push({ predicate, resolve, timer });
      });
    },
    close() {
      socket.destroy();
    },
  };
}

async function waitUntil(predicate, timeoutMs = 2000) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    if (predicate()) return;
    await new Promise((resolve) => setTimeout(resolve, 10));
  }
  throw new Error('condition was not reached');
}

test('plain TCP pairing, authenticated reconnect, approval and stop messages', async () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'dsh-device-bridge-server-'));
  try {
    const pairing = new PairingStore({ file: path.join(dir, 'pairings.json') });
    const code = pairing.createPairingCode();
    assert.match(code.code, /^\d{6}$/);
    const connected = [];
    const disconnected = [];
    const approvals = [];
    const stops = [];
    let server;
    server = new DeviceServer({
      host: '127.0.0.1',
      port: 0,
      pairing,
      serverName: 'test-pc',
      hooks: {
        onConnected: (info) => {
          connected.push(info);
          server.send({
            v: PROTOCOL_VERSION,
            type: 'reset',
            seq: 1,
            session: { title: 'Test task' },
            binding: 'binding-1',
            runState: 'running',
            approval: null,
          });
        },
        onDisconnected: (info) => disconnected.push(info),
        onApproval: (message) => approvals.push(message),
        onStop: (message) => stops.push(message),
      },
    });
    const port = await server.start();
    const client = createClient(port);
    await client.ready;
    client.send({ v: PROTOCOL_VERSION, type: 'pair', deviceId: 'dev-1', deviceName: 'HEI MAO POD', code: code.code });
    const welcome = await client.waitFor((message) => message.type === 'welcome');
    assert.equal(welcome.deviceId, 'dev-1');
    assert.equal(welcome.protocol, `dsh-device-bridge/${PROTOCOL_VERSION}`);
    assert.ok(welcome.token.length > 20);
    const reset = await client.waitFor((message) => message.type === 'reset');
    assert.equal(reset.session.title, 'Test task');
    assert.equal(connected.length, 1);
    assert.equal(connected[0].newPair, true);
    assert.equal(server.isConnected(), true);

    client.send({ v: PROTOCOL_VERSION, type: 'approval', id: 'ap_1', decision: 'allow' });
    client.send({ v: PROTOCOL_VERSION, type: 'stop', binding: 'binding-1', requestId: 'req-1' });
    await waitUntil(() => approvals.length === 1 && stops.length === 1);
    assert.deepEqual(approvals[0], { v: PROTOCOL_VERSION, type: 'approval', id: 'ap_1', decision: 'allow' });
    assert.deepEqual(stops[0], { v: PROTOCOL_VERSION, type: 'stop', binding: 'binding-1', requestId: 'req-1' });

    client.close();
    await waitUntil(() => disconnected.length === 1);
    assert.equal(server.isConnected(), false);

    const second = createClient(port);
    await second.ready;
    second.send({ v: PROTOCOL_VERSION, type: 'auth', deviceId: 'dev-1', token: welcome.token });
    const reconnectWelcome = await second.waitFor((message) => message.type === 'welcome');
    assert.equal(reconnectWelcome.token, undefined);
    await waitUntil(() => connected.length === 2);
    assert.equal(connected[1].newPair, false);
    await waitUntil(() => server.isConnected());
    second.close();
    await waitUntil(() => disconnected.length === 2);

    const third = createClient(port);
    await third.ready;
    third.send({ v: PROTOCOL_VERSION, type: 'auth', deviceId: 'dev-1', token: 'wrong-token' });
    const error = await third.waitFor((message) => message.type === 'error');
    assert.equal(error.code, 'auth_failed');
    third.close();
    await server.stop();
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('unsupported protocol and unauthenticated messages are rejected', async () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'dsh-device-bridge-server2-'));
  try {
    const pairing = new PairingStore({ file: path.join(dir, 'pairings.json') });
    const server = new DeviceServer({ host: '127.0.0.1', port: 0, pairing });
    const port = await server.start();
    const client = createClient(port);
    await client.ready;

    client.send({ v: 1, type: 'pair', deviceId: 'old', code: '123456' });
    let error = await client.waitFor((message) => message.type === 'error');
    assert.equal(error.code, 'unsupported_protocol');

    const second = createClient(port);
    await second.ready;
    second.send({ v: PROTOCOL_VERSION, type: 'approval', id: 'ap', decision: 'allow' });
    error = await second.waitFor((message) => message.type === 'error');
    assert.equal(error.code, 'auth_required');
    client.close();
    second.close();
    await server.stop();
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});
