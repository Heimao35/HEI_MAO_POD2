import test from 'node:test';
import assert from 'node:assert/strict';
import { handleConsoleRequest } from '../lib/console-api.js';

function jsonRequest(method, body, path = '/api/dsh-device-bridge/console/test') {
  const init = { method };
  if (body !== undefined) {
    init.headers = { 'content-type': 'application/json' };
    init.body = typeof body === 'string' ? body : JSON.stringify(body);
  }
  return new Request(`http://127.0.0.1${path}`, init);
}

function makeBridge() {
  const calls = [];
  let paired = false;
  let testActive = false;
  const bridge = {
    closed: false,
    admin: {
      state: () => ({
        device: { paired, status: paired ? 'connected' : 'unpaired' },
        pcName: 'Test PC',
        network: { discoveryPort: 47320, addresses: ['192.168.1.10'] },
        test: { active: testActive },
      }),
    },
    startDeviceTest() {
      calls.push({ action: 'test' });
      if (!paired) {
        const error = new Error('设备未连接');
        error.code = 'not_connected';
        throw error;
      }
      testActive = true;
      return bridge.admin.state();
    },
    stopDeviceTest() {
      calls.push({ action: 'testStop' });
      testActive = false;
      return bridge.admin.state();
    },
    async searchDevices(options) {
      calls.push({ action: 'discover', options });
      return [];
    },
    startPairing(deviceId) {
      calls.push({ action: 'pair', deviceId });
      if (deviceId === 'missing') {
        const error = new Error('the device is no longer in the search results');
        error.code = 'device_not_found';
        throw error;
      }
      paired = true;
      return { deviceId, deviceName: 'HEI MAO POD', host: '192.168.1.50', tcpPort: 47321, startedAt: Date.now() };
    },
    async unpairDevice() {
      calls.push({ action: 'unpair' });
      if (!paired) {
        const error = new Error('this PC has no paired device');
        error.code = 'not_paired';
        throw error;
      }
      paired = false;
      return { ok: true };
    },
    revokeDevice() {
      calls.push({ action: 'revoke' });
      paired = false;
    },
  };
  return { bridge, calls };
}

test('console routes mirror the admin API and validate requests', async () => {
  const { bridge, calls } = makeBridge();

  let response = await handleConsoleRequest(bridge, 'state', jsonRequest('GET'));
  assert.equal(response.status, 200);
  assert.equal((await response.json()).device.paired, false);
  assert.equal((await handleConsoleRequest(bridge, 'state', jsonRequest('POST', {}))).status, 405);
  assert.equal((await handleConsoleRequest(bridge, 'pair', jsonRequest('GET'))).status, 405);

  response = await handleConsoleRequest(bridge, 'discover', jsonRequest('POST', { host: 'not-an-ip' }));
  assert.equal(response.status, 400);
  assert.equal((await response.json()).error, 'invalid_host');
  assert.equal(calls.length, 0);

  response = await handleConsoleRequest(bridge, 'discover', jsonRequest('POST', { host: '192.168.1.50' }));
  assert.equal(response.status, 200);
  assert.deepEqual(calls.at(-1), { action: 'discover', options: { host: '192.168.1.50' } });

  response = await handleConsoleRequest(bridge, 'pair', jsonRequest('POST', { deviceId: 'device-1' }));
  assert.equal(response.status, 202);
  const paired = await response.json();
  assert.equal(paired.device.paired, true);
  assert.equal(paired.pairingInProgress.deviceId, 'device-1');

  response = await handleConsoleRequest(bridge, 'pair', jsonRequest('POST', { deviceId: 'missing' }));
  assert.equal(response.status, 404);
  assert.equal((await response.json()).error, 'device_not_found');

  response = await handleConsoleRequest(bridge, 'unpair', jsonRequest('POST'));
  assert.equal(response.status, 200);
  assert.equal((await response.json()).device.paired, false);

  response = await handleConsoleRequest(bridge, 'unpair', jsonRequest('POST'));
  assert.equal(response.status, 409);
  assert.equal((await response.json()).error, 'not_paired');

  response = await handleConsoleRequest(bridge, 'revoke', jsonRequest('POST'));
  assert.equal(response.status, 200);
  assert.ok(calls.some((call) => call.action === 'revoke'));

  response = await handleConsoleRequest(bridge, 'test', jsonRequest('GET'));
  assert.equal(response.status, 405);
  response = await handleConsoleRequest(bridge, 'test', jsonRequest('POST', {}));
  assert.equal(response.status, 409);
  assert.equal((await response.json()).error, 'not_connected');

  await handleConsoleRequest(bridge, 'pair', jsonRequest('POST', { deviceId: 'device-1' }));
  response = await handleConsoleRequest(bridge, 'test', jsonRequest('POST', {}));
  assert.equal(response.status, 202);
  assert.equal((await response.json()).test.active, true);
  response = await handleConsoleRequest(bridge, 'testStop', jsonRequest('POST', {}));
  assert.equal(response.status, 200);
  assert.equal((await response.json()).test.active, false);
  assert.ok(calls.some((call) => call.action === 'test'));
  assert.ok(calls.some((call) => call.action === 'testStop'));
  assert.equal((await handleConsoleRequest(bridge, 'testStop', jsonRequest('GET'))).status, 405);

  response = await handleConsoleRequest(bridge, 'discover', jsonRequest('POST', 'x'.repeat(9_000)));
  assert.equal(response.status, 413);

  bridge.closed = true;
  response = await handleConsoleRequest(bridge, 'state', jsonRequest('GET'));
  assert.equal(response.status, 503);
});
