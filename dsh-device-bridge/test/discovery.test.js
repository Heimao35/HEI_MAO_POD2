import test from 'node:test';
import assert from 'node:assert/strict';
import dgram from 'node:dgram';
import { DiscoveryClient, PROTOCOL_ID, broadcastAddress } from '../lib/discovery.js';
import { PROTOCOL_VERSION } from '../lib/frames.js';

async function makeResponder(handler) {
  const socket = dgram.createSocket('udp4');
  await new Promise((resolve) => socket.bind(0, '127.0.0.1', resolve));
  socket.on('message', (buffer, rinfo) => {
    let message;
    try {
      message = JSON.parse(buffer.toString('utf8'));
    } catch {
      return;
    }
    handler(message, (payload) => socket.send(Buffer.from(JSON.stringify(payload)), rinfo.port, rinfo.address));
  });
  return {
    port: socket.address().port,
    close: () => new Promise((resolve) => socket.close(resolve)),
  };
}

test('discovery sends a query and accepts a matching announce with source address', async () => {
  let received;
  const responder = await makeResponder((message, reply) => {
    received = message;
    reply({
      v: PROTOCOL_VERSION,
      type: 'announce',
      protocol: PROTOCOL_ID,
      nonce: message.nonce,
      deviceId: 'pod-1',
      deviceName: 'HEI MAO POD',
      tcpPort: 47321,
      paired: false,
      pairingOpen: true,
    });
  });
  const discovery = new DiscoveryClient({
    targets: [{ host: '127.0.0.1', port: responder.port }],
    timeoutMs: 500,
    log: { warn() {} },
  });
  try {
    const devices = await discovery.scan();
    assert.deepEqual(received && { v: received.v, type: received.type, protocol: received.protocol }, {
      v: PROTOCOL_VERSION,
      type: 'discover',
      protocol: PROTOCOL_ID,
    });
    assert.equal(typeof received.nonce, 'string');
    assert.equal(received.nonce.length > 10, true);
    assert.equal(devices.length, 1);
    assert.equal(devices[0].deviceId, 'pod-1');
    assert.equal(devices[0].deviceName, 'HEI MAO POD');
    assert.equal(devices[0].host, '127.0.0.1');
    assert.equal(devices[0].tcpPort, 47321);
    assert.equal(devices[0].paired, false);
    assert.equal(devices[0].pairingOpen, true);
  } finally {
    discovery.close();
    await responder.close();
  }
});

test('discovery ignores stale or malformed announces and cancels cleanly', async () => {
  const responder = await makeResponder((message, reply) => {
    reply({
      v: PROTOCOL_VERSION,
      type: 'announce',
      protocol: PROTOCOL_ID,
      nonce: `${message.nonce}-stale`,
      deviceId: 'pod-2',
      deviceName: 'Wrong nonce',
      tcpPort: 47321,
      paired: false,
      pairingOpen: true,
    });
    reply({
      v: PROTOCOL_VERSION,
      type: 'announce',
      protocol: PROTOCOL_ID,
      nonce: message.nonce,
      deviceId: 'pod-3',
      deviceName: 'Valid Pod',
      tcpPort: 47321,
      paired: true,
      pairingOpen: false,
    });
  });
  const discovery = new DiscoveryClient({
    targets: [{ host: '127.0.0.1', port: responder.port }],
    timeoutMs: 300,
    log: { warn() {} },
  });
  try {
    const devices = await discovery.scan();
    assert.equal(devices.length, 1);
    assert.equal(devices[0].deviceId, 'pod-3');
    assert.equal(devices[0].paired, true);
    assert.equal(devices[0].pairingOpen, false);
  } finally {
    discovery.close();
    await responder.close();
  }

  const silent = new DiscoveryClient({
    targets: [{ host: '127.0.0.1', port: 9 }],
    timeoutMs: 5_000,
    log: { warn() {} },
  });
  const startedAt = Date.now();
  const pending = silent.scan();
  setTimeout(() => silent.close(), 40);
  assert.deepEqual(await pending, []);
  assert.equal(Date.now() - startedAt < 1_000, true);
  assert.equal(broadcastAddress('192.168.1.44', '255.255.255.0'), '192.168.1.255');
});

test('discovery adds a manual unicast IP target to the broadcast scan', async () => {
  const responder = await makeResponder((message, reply) => {
    reply({
      v: PROTOCOL_VERSION,
      type: 'announce',
      protocol: PROTOCOL_ID,
      nonce: message.nonce,
      deviceId: 'manual-pod',
      deviceName: 'Manual Pod',
      tcpPort: 47321,
      paired: false,
      pairingOpen: true,
    });
  });
  const discovery = new DiscoveryClient({
    targets: [{ host: '127.0.0.1', port: 9 }],
    timeoutMs: 300,
    log: { warn() {} },
  });
  try {
    const devices = await discovery.scan({
      timeoutMs: 300,
      extraTargets: [{ host: '127.0.0.1', port: responder.port }],
    });
    assert.equal(devices.length, 1);
    assert.equal(devices[0].deviceId, 'manual-pod');
  } finally {
    discovery.close();
    await responder.close();
  }
});
