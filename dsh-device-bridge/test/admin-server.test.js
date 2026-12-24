import test from 'node:test';
import assert from 'node:assert/strict';
import { AdminServer } from '../lib/admin-server.js';

test('admin UI is loopback-only, token-gated and drives pairing/revocation', async () => {
  let paired = false;
  let code = { code: 'AAAA-BBBB-CCCC-DDDD', expiresAt: new Date(Date.now() + 60_000).toISOString() };
  const bridge = {
    pairing: {
      get device() { return paired ? { id: 'dev-1' } : null; },
      createPairingCode() {
        code = { code: 'EEEE-FFFF-GGGG-HHHH', expiresAt: new Date(Date.now() + 60_000).toISOString() };
        return code;
      },
    },
    revokeDevice() {
      paired = false;
      code = { code: 'IIII-JJJJ-KKKK-LLLL', expiresAt: new Date(Date.now() + 60_000).toISOString() };
    },
    adminState() {
      return {
        session: null,
        runState: 'idle',
        focus: { known: false, sessionId: null },
        device: { paired, info: paired ? { id: 'dev-1', name: 'Pod' } : null, connected: false },
        pairing: paired ? null : code,
      };
    },
    server: { actualPort: 47_321 },
    serverError: null,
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

    const state = await (await fetch(new URL('api/state', url))).json();
    assert.equal(state.pairing.code, 'AAAA-BBBB-CCCC-DDDD');
    assert.equal(state.network.port, 47_321);

    const forbidden = await fetch(new URL('api/pairing/new', url), { method: 'POST', body: '{}' });
    assert.equal(forbidden.status, 403);

    const created = await fetch(new URL('api/pairing/new', url), {
      method: 'POST',
      headers: { 'content-type': 'application/json', 'x-admin-token': 'test-admin-token' },
      body: '{}',
    });
    assert.equal(created.status, 200);
    assert.equal((await created.json()).pairing.code, 'EEEE-FFFF-GGGG-HHHH');

    paired = true;
    const revoked = await fetch(new URL('api/revoke', url), {
      method: 'POST',
      headers: { 'content-type': 'application/json', 'x-admin-token': 'test-admin-token' },
      body: '{}',
    });
    assert.equal(revoked.status, 200);
    assert.equal((await revoked.json()).pairing.code, 'IIII-JJJJ-KKKK-LLLL');
    assert.equal((await fetch(new URL('wrong-path', url))).status, 404);
  } finally {
    await admin.stop();
  }
});
