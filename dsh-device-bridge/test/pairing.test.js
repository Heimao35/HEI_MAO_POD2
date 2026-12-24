import test from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { randomBytes } from 'node:crypto';
import { PairingStore, PairingError, PAIRING_FILE_VERSION } from '../lib/pairing.js';

function temporaryFile() {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'dsh-device-bridge-pairing-'));
  return { dir, file: path.join(dir, 'pairings.json') };
}

test('PC pairing record is persisted with endpoint, token and name and can be revoked', () => {
  const { dir, file } = temporaryFile();
  try {
    let now = 1_000_000;
    const token = randomBytes(32).toString('base64url');
    const store = new PairingStore({ file, now: () => now });
    assert.deepEqual(store.status(), { paired: false, device: null });

    const device = store.recordDevice({
      id: 'device-1',
      name: 'P4 Pod',
      token,
      host: '192.168.1.20',
      port: 47321,
    });
    assert.equal(device.id, 'device-1');
    assert.equal(device.name, 'P4 Pod');
    assert.equal(device.host, '192.168.1.20');
    assert.equal(device.port, 47321);
    assert.equal(store.getToken(), token);
    assert.equal(fs.readFileSync(file, 'utf8').includes(token), true, 'the PC must retain the token it has to present on reconnect');

    const parsed = JSON.parse(fs.readFileSync(file, 'utf8'));
    assert.equal(parsed.version, PAIRING_FILE_VERSION);
    assert.equal(parsed.device.token, token);
    assert.throws(
      () => store.recordDevice({ id: 'device-2', name: 'Other', token, host: '192.168.1.21', port: 47321 }),
      (error) => error instanceof PairingError && error.code === 'already_paired',
    );

    assert.equal(store.updateEndpoint('192.168.1.22', 50001), true);
    assert.equal(store.updateEndpoint('192.168.1.22', 50001), false);
    assert.equal(store.updateDeviceName('Renamed Pod'), true);
    now = 2_000_000;
    const reloaded = new PairingStore({ file, now: () => now });
    assert.deepEqual(reloaded.publicDevice(), {
      id: 'device-1',
      name: 'Renamed Pod',
      host: '192.168.1.22',
      port: 50001,
      pairedAt: new Date(1_000_000).toISOString(),
    });
    assert.equal(reloaded.getToken(), token);

    reloaded.revoke();
    assert.equal(reloaded.status().paired, false);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('legacy pairing files are set aside because v1 hashes cannot authenticate a v4 device', () => {
  const { dir, file } = temporaryFile();
  try {
    fs.writeFileSync(file, JSON.stringify({
      version: 1,
      device: {
        id: 'old-device',
        name: 'Old',
        tokenHash: '0'.repeat(64),
        pairedAt: new Date().toISOString(),
      },
    }));
    const store = new PairingStore({ file });
    assert.equal(store.status().paired, false);
    assert.equal(fs.existsSync(file), false);
    assert.equal(fs.readdirSync(dir).some((name) => name.startsWith('pairings.json.v1-')), true);
    assert.throws(
      () => store.recordDevice({ id: 'x', name: 'ok', token: 'short', host: '127.0.0.1', port: 47321 }),
      (error) => error.code === 'invalid_token',
    );
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});
