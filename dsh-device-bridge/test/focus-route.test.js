import test from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { DeviceBridge } from '../lib/bridge.js';

function makeAgent(id, status = 'idle') {
  return {
    id,
    status,
    session: { id, seq: 0, title: `Session ${id}`, header: { cwd: '/workspace' } },
    cancel() {},
  };
}

test('focus route follows the DSH UI selection and rejects malformed reports', async () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'dsh-device-bridge-focus-'));
  const first = makeAgent('s1', 'running');
  const second = makeAgent('s2', 'idle');
  const ctx = {
    get(name) {
      if (name === 'agents') return { roots: () => [first, second] };
      if (name === 'sessionTitle') return { get: (session) => session.title };
      return undefined;
    },
  };
  const bridge = new DeviceBridge({
    ctx,
    dataDir: dir,
    host: '127.0.0.1',
    port: 0,
    adminPort: 0,
    log: { info() {}, warn() {} },
  });
  try {
    bridge.seedAgents([first, second]);
    assert.equal(bridge.mirror.getCurrentId(), 's1');
    assert.equal(bridge.adminState().focus.known, false);

    const focus = (sessionId) => bridge.handleFocusRequest(new Request('http://127.0.0.1/api/dsh-device-bridge/focus', {
      method: 'POST',
      headers: { 'content-type': 'application/json' },
      body: JSON.stringify({ sessionId }),
    }));

    assert.equal((await focus('s2')).status, 204);
    assert.equal(bridge.mirror.getCurrentId(), 's2');
    assert.deepEqual(bridge.adminState().focus, { known: true, sessionId: 's2' });

    // The client half sends null when the main area is not showing a session.
    assert.equal((await focus(null)).status, 204);
    assert.equal(bridge.mirror.getCurrentId(), null);
    assert.deepEqual(bridge.adminState().focus, { known: true, sessionId: null });

    // A direct prompt in a background session no longer selects it.
    bridge.observeSessionEvent(first.session, {
      seq: 1,
      type: 'user/message',
      data: { role: 'user', source: { kind: 'user' }, content: [{ type: 'text', text: 'background' }] },
    });
    assert.equal(bridge.mirror.getCurrentId(), null);

    assert.equal((await focus('s2')).status, 204);
    assert.equal(bridge.mirror.getCurrentId(), 's2');

    assert.equal((await bridge.handleFocusRequest(new Request('http://127.0.0.1/api/dsh-device-bridge/focus', {
      method: 'POST',
      body: JSON.stringify({ sessionId: 7 }),
    }))).status, 400);
    assert.equal((await bridge.handleFocusRequest(new Request('http://127.0.0.1/api/dsh-device-bridge/focus', {
      method: 'POST',
      body: JSON.stringify({}),
    }))).status, 400);
    assert.equal((await bridge.handleFocusRequest(new Request('http://127.0.0.1/api/dsh-device-bridge/focus', {
      method: 'POST',
      body: 'x'.repeat(4096),
    }))).status, 413);
    assert.equal((await bridge.handleFocusRequest(new Request('http://127.0.0.1/api/dsh-device-bridge/focus', {
      method: 'GET',
    }))).status, 405);
  } finally {
    await bridge.close();
    fs.rmSync(dir, { recursive: true, force: true });
  }
});
