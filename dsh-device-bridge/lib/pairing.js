import { randomBytes, randomInt, createHash, timingSafeEqual } from 'node:crypto';
import fs from 'node:fs';
import path from 'node:path';

export const PAIRING_CODE_TTL_MS = 15 * 60 * 1000;

export class PairingError extends Error {
  constructor(code, message) {
    super(message);
    this.name = 'PairingError';
    this.code = code;
  }
}

export function normalizePairingCode(value) {
  return String(value ?? '').toUpperCase().replace(/[^A-Z0-9]/g, '');
}

function generatePairingCode() {
  // Simple mode: a short numeric code is enough because this link is intended
  // only for a trusted LAN and is explicitly unencrypted.
  return String(randomInt(0, 1_000_000)).padStart(6, '0');
}

function hashToken(token) {
  return createHash('sha256').update(String(token), 'utf8').digest('hex');
}

function equalText(left, right) {
  const a = Buffer.from(String(left), 'utf8');
  const b = Buffer.from(String(right), 'utf8');
  return a.length === b.length && timingSafeEqual(a, b);
}

function validDeviceId(value) {
  return typeof value === 'string' && /^[A-Za-z0-9._:-]{1,64}$/.test(value);
}

function cleanDeviceName(value) {
  if (typeof value !== 'string') return null;
  const cleaned = value.replace(/[\u0000-\u001f\u007f]/g, ' ').replace(/\s+/g, ' ').trim();
  if (cleaned.length === 0) return null;
  return Array.from(cleaned).slice(0, 64).join('');
}

function validStoredDevice(device) {
  return (
    device !== null &&
    typeof device === 'object' &&
    validDeviceId(device.id) &&
    typeof device.name === 'string' &&
    device.name.length > 0 &&
    typeof device.tokenHash === 'string' &&
    /^[a-f0-9]{64}$/.test(device.tokenHash) &&
    typeof device.pairedAt === 'string'
  );
}

/**
 * One-device pairing record and the current one-time pairing code.
 *
 * The long-lived device token is never written to disk; only its SHA-256 hash
 * is retained. Pairing codes live only in memory and expire.
 */
export class PairingStore {
  constructor({ file, log = () => {}, now = () => Date.now() }) {
    this.file = file;
    this.log = log;
    this.now = now;
    this.device = null;
    this.pairing = null;
    this.load();
  }

  load() {
    let raw;
    try {
      raw = fs.readFileSync(this.file, 'utf8');
    } catch (error) {
      if (error?.code !== 'ENOENT') this.log.warn(`cannot read pairing file ${this.file}: ${String(error?.message ?? error)}`);
      return;
    }
    try {
      const parsed = JSON.parse(raw);
      if (parsed && parsed.version === 1 && (parsed.device === null || validStoredDevice(parsed.device))) {
        this.device = parsed.device;
        return;
      }
      throw new Error('unsupported pairing file shape');
    } catch (error) {
      // A damaged record cannot authenticate anything. Keep a copy for
      // diagnosis and start unpaired; a new pairing code is still required.
      try {
        const backup = `${this.file}.corrupt-${this.now()}`;
        fs.renameSync(this.file, backup);
        this.log.warn(`invalid pairing file moved to ${backup}: ${String(error?.message ?? error)}`);
      } catch (renameError) {
        this.log.warn(`invalid pairing file could not be preserved: ${String(renameError?.message ?? renameError)}`);
      }
      this.device = null;
    }
  }

  save() {
    fs.mkdirSync(path.dirname(this.file), { recursive: true });
    const body = JSON.stringify({ version: 1, device: this.device }, null, 2);
    const temporary = `${this.file}.tmp-${process.pid}`;
    fs.writeFileSync(temporary, body, { encoding: 'utf8', mode: 0o600 });
    fs.renameSync(temporary, this.file);
  }

  /** Create a new one-time code when no device is paired. */
  createPairingCode() {
    if (this.device) throw new PairingError('already_paired', 'a device is already paired; revoke it first');
    const code = generatePairingCode();
    this.pairing = { code, expiresAt: this.now() + PAIRING_CODE_TTL_MS };
    return { code: this.pairing.code, expiresAt: this.pairing.expiresAt };
  }

  /** Return a live code, creating one only when a caller explicitly asks. */
  ensurePairingCode() {
    if (this.device) return null;
    if (this.pairing && this.pairing.expiresAt > this.now()) return this.pairing;
    this.pairing = null;
    return this.createPairingCode();
  }

  clearPairingCode() {
    this.pairing = null;
  }

  pair(deviceId, deviceName, code) {
    if (!validDeviceId(deviceId)) throw new PairingError('invalid_device_id', 'deviceId must match [A-Za-z0-9._:-]{1,64}');
    const name = cleanDeviceName(deviceName);
    if (!name) throw new PairingError('invalid_device_name', 'deviceName must be a non-empty printable string of at most 64 characters');
    if (this.device) throw new PairingError('already_paired', 'a device is already paired');
    if (!this.pairing) throw new PairingError('pairing_unavailable', 'no pairing code is active');
    if (this.pairing.expiresAt <= this.now()) {
      this.pairing = null;
      throw new PairingError('pairing_expired', 'the pairing code has expired');
    }
    if (!equalText(normalizePairingCode(code), normalizePairingCode(this.pairing.code))) {
      throw new PairingError('pairing_invalid', 'the pairing code is not valid');
    }

    const token = randomBytes(32).toString('base64url');
    this.device = {
      id: deviceId,
      name,
      tokenHash: hashToken(token),
      pairedAt: new Date(this.now()).toISOString(),
    };
    this.pairing = null;
    this.save();
    return { device: this.publicDevice(), token };
  }

  authenticate(deviceId, token) {
    if (!this.device || typeof token !== 'string' || !validDeviceId(deviceId)) {
      throw new PairingError('auth_failed', 'device authentication failed');
    }
    const candidate = hashToken(token);
    if (!equalText(deviceId, this.device.id) || !equalText(candidate, this.device.tokenHash)) {
      throw new PairingError('auth_failed', 'device authentication failed');
    }
    return this.publicDevice();
  }

  revoke() {
    this.device = null;
    this.pairing = null;
    this.save();
  }

  publicDevice() {
    if (!this.device) return null;
    return {
      id: this.device.id,
      name: this.device.name,
      pairedAt: this.device.pairedAt,
    };
  }

  status() {
    const pairing = !this.device && this.pairing && this.pairing.expiresAt > this.now() ? this.pairing : null;
    return {
      paired: this.device !== null,
      device: this.publicDevice(),
      pairing: pairing
        ? { code: pairing.code, expiresAt: new Date(pairing.expiresAt).toISOString(), ttlMs: pairing.expiresAt - this.now() }
        : null,
    };
  }
}
