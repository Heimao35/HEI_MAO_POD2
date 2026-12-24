import fs from 'node:fs';
import path from 'node:path';

export const PAIRING_FILE_VERSION = 2;

export class PairingError extends Error {
  constructor(code, message) {
    super(message);
    this.name = 'PairingError';
    this.code = code;
  }
}

export function validDeviceId(value) {
  return typeof value === 'string' && /^[A-Za-z0-9._:-]{1,64}$/.test(value);
}

export function cleanDeviceName(value) {
  if (typeof value !== 'string') return null;
  const cleaned = value.replace(/[\u0000-\u001f\u007f]/g, ' ').replace(/\s+/g, ' ').trim();
  if (cleaned.length === 0) return null;
  return Array.from(cleaned).slice(0, 64).join('');
}

function validToken(value) {
  return typeof value === 'string' && /^[A-Za-z0-9_-]{32,128}$/.test(value);
}

function validHost(value) {
  return typeof value === 'string'
    && value.length > 0
    && value.length <= 255
    && !/[\u0000-\u001f\u007f]/.test(value);
}

function validPort(value) {
  return Number.isInteger(value) && value >= 1 && value <= 65535;
}

function validStoredDevice(device) {
  return (
    device !== null &&
    typeof device === 'object' &&
    validDeviceId(device.id) &&
    typeof device.name === 'string' &&
    device.name.length > 0 &&
    device.name.length <= 64 &&
    validToken(device.token) &&
    validHost(device.host) &&
    validPort(device.port) &&
    typeof device.pairedAt === 'string' &&
    !Number.isNaN(Date.parse(device.pairedAt))
  );
}

/**
 * Local PC-side record for the one device this plugin controls.
 *
 * Protocol v3 makes the PC the TCP client and therefore the party that must
 * present the pairing token on reconnects. The token is stored in plaintext in
 * this local file on purpose; it is a simple convenience credential, not an
 * encrypted secret. The simple-mode warning in README.md still applies.
 */
export class PairingStore {
  constructor({ file, log = { warn() {} }, now = () => Date.now() }) {
    this.file = file;
    this.log = log;
    this.now = now;
    this.device = null;
    this.load();
  }

  load() {
    let raw;
    try {
      raw = fs.readFileSync(this.file, 'utf8');
    } catch (error) {
      if (error?.code !== 'ENOENT') this.log.warn?.(`cannot read pairing file ${this.file}: ${String(error?.message ?? error)}`);
      return;
    }
    try {
      const parsed = JSON.parse(raw);
      if (parsed && parsed.version === PAIRING_FILE_VERSION
        && (parsed.device === null || validStoredDevice(parsed.device))) {
        this.device = parsed.device;
        return;
      }
      if (parsed && parsed.version === 1) {
        // v1 belonged to the old device-connects-to-PC shape and only stored a
        // token hash. It cannot authenticate a v3 device, so preserve it for
        // diagnosis and require a fresh pairing instead of failing startup.
        const backup = `${this.file}.v1-${this.now()}`;
        try {
          fs.renameSync(this.file, backup);
          this.log.warn?.(`legacy pairing file moved to ${backup}; pairing is required again`);
        } catch (renameError) {
          this.log.warn?.(`legacy pairing file could not be preserved: ${String(renameError?.message ?? renameError)}`);
        }
        this.device = null;
        return;
      }
      throw new Error('unsupported pairing file shape');
    } catch (error) {
      try {
        const backup = `${this.file}.corrupt-${this.now()}`;
        fs.renameSync(this.file, backup);
        this.log.warn?.(`invalid pairing file moved to ${backup}: ${String(error?.message ?? error)}`);
      } catch (renameError) {
        this.log.warn?.(`invalid pairing file could not be preserved: ${String(renameError?.message ?? renameError)}`);
      }
      this.device = null;
    }
  }

  save() {
    fs.mkdirSync(path.dirname(this.file), { recursive: true });
    const body = JSON.stringify({ version: PAIRING_FILE_VERSION, device: this.device }, null, 2);
    const temporary = `${this.file}.tmp-${process.pid}`;
    fs.writeFileSync(temporary, body, { encoding: 'utf8', mode: 0o600 });
    fs.renameSync(temporary, this.file);
  }

  recordDevice({ id, name, token, host, port }) {
    if (this.device) throw new PairingError('already_paired', 'a device is already paired locally');
    if (!validDeviceId(id)) throw new PairingError('invalid_device_id', 'deviceId must match [A-Za-z0-9._:-]{1,64}');
    const cleanedName = cleanDeviceName(name);
    if (!cleanedName) throw new PairingError('invalid_device_name', 'deviceName must be a non-empty printable string of at most 64 characters');
    if (!validToken(token)) throw new PairingError('invalid_token', 'pairing token must be 32 to 128 base64url characters');
    if (!validHost(host)) throw new PairingError('invalid_host', 'device host is invalid');
    if (!validPort(port)) throw new PairingError('invalid_port', 'device port is invalid');
    this.device = {
      id,
      name: cleanedName,
      token,
      host,
      port,
      pairedAt: new Date(this.now()).toISOString(),
    };
    this.save();
    return this.publicDevice();
  }

  updateEndpoint(host, port) {
    if (!this.device) return false;
    if (!validHost(host) || !validPort(port)) return false;
    if (this.device.host === host && this.device.port === port) return false;
    this.device.host = host;
    this.device.port = port;
    this.save();
    return true;
  }

  updateDeviceName(name) {
    if (!this.device) return false;
    const cleanedName = cleanDeviceName(name);
    if (!cleanedName || cleanedName === this.device.name) return false;
    this.device.name = cleanedName;
    this.save();
    return true;
  }

  revoke() {
    this.device = null;
    this.save();
  }

  getToken() {
    return this.device?.token ?? null;
  }

  publicDevice() {
    if (!this.device) return null;
    return {
      id: this.device.id,
      name: this.device.name,
      host: this.device.host,
      port: this.device.port,
      pairedAt: this.device.pairedAt,
    };
  }

  status() {
    return {
      paired: this.device !== null,
      device: this.publicDevice(),
    };
  }
}
