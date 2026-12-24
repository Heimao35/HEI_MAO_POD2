import test from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { PairingStore, PairingError, normalizePairingCode, PAIRING_CODE_TTL_MS } from '../lib/pairing.js';

function temporaryFile() {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'dsh-device-bridge-pairing-'));
  return { dir, file: path.join(dir, 'pairings.json') };
}

test('pairing is one-time, token-authenticated and persisted as a hash', () => {
  const { dir, file } = temporaryFile();
  try {
    let now = 1_000_000;
    const store = new PairingStore({ file, now: () => now });
    const code = store.createPairingCode();
    assert.match(code.code, /^\d{6}$/);
    assert.equal(code.expiresAt, now + PAIRING_CODE_TTL_MS);

    const paired = store.pair('device-1', 'P4 Pod', code.code.toLowerCase().replaceAll('-', ' '));
    assert.equal(paired.device.id, 'device-1');
    assert.ok(paired.token.length > 20);
    assert.equal(fs.readFileSync(file, 'utf8').includes(paired.token), false, 'raw token must not be persisted');
    assert.equal(store.pairing, null, 'pairing code is consumed');

    assert.throws(() => store.pair('device-2', 'Other', code.code), (error) => error instanceof PairingError && error.code === 'already_paired');
    assert.equal(store.authenticate('device-1', paired.token).name, 'P4 Pod');
    assert.throws(() => store.authenticate('device-1', `${paired.token}x`), (error) => error.code === 'auth_failed');
    assert.throws(() => store.authenticate('device-2', paired.token), (error) => error.code === 'auth_failed');

    const reloaded = new PairingStore({ file, now: () => now });
    assert.equal(reloaded.authenticate('device-1', paired.token).id, 'device-1');

    reloaded.revoke();
    assert.equal(reloaded.status().paired, false);
    assert.throws(() => reloaded.authenticate('device-1', paired.token), (error) => error.code === 'auth_failed');
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('pairing codes expire and are not normalized from unrelated punctuation-free forms', () => {
  const { dir, file } = temporaryFile();
  try {
    let now = 5_000;
    const store = new PairingStore({ file, now: () => now });
    const code = store.createPairingCode();
    now += PAIRING_CODE_TTL_MS + 1;
    assert.equal(store.status().pairing, null);
    assert.throws(() => store.pair('device-1', 'Pod', code.code), (error) => error.code === 'pairing_expired');
    assert.equal(normalizePairingCode('12 34--56'), '123456');
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});
