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

async function startFakeDevice() {
  const messages = [];
  const connections = [];
  const server = net.createServer((socket) => {
    const parser = new FrameParser();
    const conn = {
      socket,
      send(message) {
        socket.write(encodeMessage(message));
      },
    };
    connections.push(conn);
    socket.on('data', (chunk) => {
      for (const message of parser.push(chunk)) {
        messages.push(message);
        if (message.type === 'pair') {
          conn.send({
            v: PROTOCOL_VERSION,
            type: 'pair_result',
            ok: true,
            deviceId: 'pod-1',
            deviceName: 'HEI MAO POD',
          });
        } else if (message.type === 'auth') {
          conn.send({
            v: PROTOCOL_VERSION,
            type: 'auth_result',
            ok: message.token === 'auth-good',
            ...(message.token === 'auth-good' ? {} : { reason: 'auth_failed' }),
          });
        } else if (message.type === 'ping') {
          conn.send({ v: PROTOCOL_VERSION, type: 'pong', t: message.t });
        }
      }
    });
  });
  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  return {
    port: server.address().port,
    messages,
    connections,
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
  const closed = [];
  const client = new DeviceClient({
    log: { info() {}, warn() {} },
    pcName: 'Test PC',
    heartbeatIntervalMs: 60,
    heartbeatTimeoutMs: 300,
    hooks: {
      onApproval: (message) => approvals.push(message),
      onStop: (message) => stops.push(message),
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
    await waitFor(() => approvals.length === 1 && stops.length === 1);
    assert.equal(approvals[0].id, 'ap_1');
    assert.equal(stops[0].binding, 'binding-1');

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
