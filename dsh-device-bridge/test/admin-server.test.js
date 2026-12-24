import test from 'node:test';
import assert from 'node:assert/strict';
import { AdminServer } from '../lib/admin-server.js';

test('admin UI is loopback-only and drives discovery, pairing and local revocation', async () => {
  let paired = false;
  let connecting = false;
  let discovered = [];
  let lastSearchArgs = null;
  const device = {
    deviceId: 'dev-1',
    deviceName: 'Pod',
    host: '192.168.1.50',
    tcpPort: 47321,
    paired: false,
    pairingOpen: true,
    seenAt: Date.now(),
  };
  const bridge = {
    discoveryPort: 47320,
    async searchDevices(options = {}) {
      lastSearchArgs = options;
      discovered = [{ ...device, canPair: !paired }];
      return discovered;
    },
    startPairing(deviceId) {
      if (deviceId !== 'dev-1') throw Object.assign(new Error('unknown device'), { code: 'device_not_found' });
      connecting = true;
      return { deviceId, deviceName: 'Pod', host: device.host, tcpPort: device.tcpPort, startedAt: Date.now() };
    },
    revokeDevice() {
      if (connecting) throw Object.assign(new Error('pairing is pending'), { code: 'pairing_in_progress' });
      paired = false;
    },
    adminState() {
      return {
        session: null,
        runState: 'idle',
        focus: { known: false, sessionId: null },
        device: {
          paired,
          info: paired ? { id: 'dev-1', name: 'Pod', host: device.host, port: device.tcpPort, pairedAt: new Date().toISOString() } : null,
          connected: false,
          status: paired ? 'searching' : 'unpaired',
          needsRepair: false,
          error: null,
        },
        discovered,
        discovery: { lastScanAt: null, error: null },
        pairingInProgress: connecting ? { deviceId: 'dev-1', deviceName: 'Pod', host: device.host, tcpPort: device.tcpPort, startedAt: Date.now() } : null,
        lastPairError: null,
        autoReconnect: true,
        pcName: 'Test PC',
      };
    },
  };
  const admin = new AdminServer({ port: 0, token: 'test-admin-token', bridge, log: { warn() {} } });
  const url = await admin.start();
  try {
    assert.match(url, /^http:\/\/127\.0\.0\.1:\d+\/test-admin-token\/$/);
    const page = await fetch(url);
    assert.equal(page.status, 200);
    const pageText = await page.text();
    assert.match(pageText, /DSH Device Bridge/);
    assert.match(pageText, /未加密连接/);
    assert.match(pageText, /搜索设备/);
    const script = pageText.match(/<script>([\s\S]*)<\/script>/);
    assert.ok(script, 'inline admin script is present');
    assert.doesNotThrow(() => new Function(script[1]));

    const state = await (await fetch(new URL('api/state', url))).json();
    assert.equal(state.pcName, 'Test PC');
    assert.equal(state.network.discoveryPort, 47320);
    assert.equal(Array.isArray(state.network.addresses), true);
    assert.equal('port' in state.network, false);

    const forbidden = await fetch(new URL('api/discover', url), { method: 'POST', body: '{}' });
    assert.equal(forbidden.status, 403);

    const headers = { 'content-type': 'application/json', 'x-admin-token': 'test-admin-token' };
    const found = await fetch(new URL('api/discover', url), { method: 'POST', headers, body: '{}' });
    assert.equal(found.status, 200);
    assert.equal((await found.json()).discovered.length, 1);
    assert.deepEqual(lastSearchArgs, {});

    const manual = await fetch(new URL('api/discover', url), {
      method: 'POST',
      headers,
      body: JSON.stringify({ host: '192.168.1.50' }),
    });
    assert.equal(manual.status, 200);
    assert.deepEqual(lastSearchArgs, { host: '192.168.1.50' });

    const badHost = await fetch(new URL('api/discover', url), {
      method: 'POST',
      headers,
      body: JSON.stringify({ host: 'not an ip' }),
    });
    assert.equal(badHost.status, 400);

    const pair = await fetch(new URL('api/pair', url), {
      method: 'POST',
      headers,
      body: JSON.stringify({ deviceId: 'dev-1' }),
    });
    assert.equal(pair.status, 202);
    assert.equal((await pair.json()).pairingInProgress.deviceName, 'Pod');

    const blockedRevoke = await fetch(new URL('api/revoke', url), { method: 'POST', headers, body: '{}' });
    assert.equal(blockedRevoke.status, 409);
    assert.equal((await blockedRevoke.json()).error, 'pairing_in_progress');

    connecting = false;
    paired = true;
    const stateAfter = await (await fetch(new URL('api/state', url))).json();
    assert.equal(stateAfter.device.paired, true);
    const revoked = await fetch(new URL('api/revoke', url), { method: 'POST', headers, body: '{}' });
    assert.equal(revoked.status, 200);
    assert.equal((await revoked.json()).device.paired, false);

    const missing = await fetch(new URL('api/pair', url), {
      method: 'POST',
      headers,
      body: JSON.stringify({ deviceId: 'missing' }),
    });
    assert.equal(missing.status, 404);
    assert.equal((await fetch(new URL('api/pairing/new', url), { method: 'POST', headers, body: '{}' })).status, 404);
    assert.equal((await fetch(new URL('wrong-path', url))).status, 404);
  } finally {
    await admin.stop();
  }
});
