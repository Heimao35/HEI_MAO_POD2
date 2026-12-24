import { createSocket } from 'node:dgram';
import { randomBytes } from 'node:crypto';
import os from 'node:os';
import { PROTOCOL_VERSION } from './frames.js';
import { cleanDeviceName, validDeviceId } from './pairing.js';

export const DEFAULT_DISCOVERY_PORT = 47_320;
export const PROTOCOL_ID = `dsh-device-bridge/${PROTOCOL_VERSION}`;
export const DEFAULT_DISCOVERY_TIMEOUT_MS = 1_500;

function ipv4ToInt(address) {
  const parts = String(address).split('.');
  if (parts.length !== 4) return null;
  let value = 0;
  for (const part of parts) {
    if (!/^\d{1,3}$/.test(part)) return null;
    const number = Number(part);
    if (number < 0 || number > 255) return null;
    value = (value * 256) + number;
  }
  return value >>> 0;
}

function intToIpv4(value) {
  return [24, 16, 8, 0].map((shift) => (value >>> shift) & 255).join('.');
}

export function broadcastAddress(address, netmask) {
  const ip = ipv4ToInt(address);
  const mask = ipv4ToInt(netmask);
  if (ip === null || mask === null) return null;
  return intToIpv4((ip | (~mask >>> 0)) >>> 0);
}

function defaultDiscoveryTargets(port, interfaceProvider = os.networkInterfaces) {
  const targets = new Map();
  const add = (host) => {
    if (typeof host !== 'string' || host.length === 0) return;
    targets.set(host, { host, port });
  };

  // The limited broadcast usually reaches one selected interface. Directed
  // broadcasts make multi-interface PCs work, which is common with Ethernet
  // plus Wi-Fi or VPN adapters.
  add('255.255.255.255');
  let interfaces = {};
  try {
    interfaces = interfaceProvider() ?? {};
  } catch {
    interfaces = {};
  }
  for (const entries of Object.values(interfaces)) {
    for (const entry of entries ?? []) {
      if (!entry || entry.family !== 'IPv4' || entry.internal) continue;
      const broadcast = broadcastAddress(entry.address, entry.netmask);
      if (broadcast && broadcast !== entry.address) add(broadcast);
    }
  }
  return [...targets.values()];
}

function validPort(value) {
  return Number.isInteger(value) && value >= 1 && value <= 65535;
}

function parseAnnounce(message, nonce, rinfo) {
  if (!message || typeof message !== 'object' || Array.isArray(message)) return null;
  if (message.v !== PROTOCOL_VERSION) return null;
  if (message.type !== 'announce') return null;
  if (message.protocol !== PROTOCOL_ID) return null;
  if (typeof message.nonce !== 'string' || message.nonce !== nonce) return null;
  if (!validDeviceId(message.deviceId)) return null;
  const deviceName = cleanDeviceName(message.deviceName);
  if (!deviceName) return null;
  if (!validPort(message.tcpPort)) return null;
  if (typeof message.paired !== 'boolean' || typeof message.pairingOpen !== 'boolean') return null;
  if (!rinfo || typeof rinfo.address !== 'string' || rinfo.address.length === 0) return null;
  return {
    deviceId: message.deviceId,
    deviceName,
    protocol: message.protocol,
    host: rinfo.address,
    tcpPort: message.tcpPort,
    paired: message.paired,
    pairingOpen: message.pairingOpen,
    seenAt: Date.now(),
  };
}

/**
 * LAN discovery requester.
 *
 * The PC sends a small UDP broadcast query and listens for direct replies from
 * devices that are currently in their DSH monitor mode. The device is the UDP
 * server; this class never binds a LAN listening port of its own.
 */
export class DiscoveryClient {
  constructor({
    port = DEFAULT_DISCOVERY_PORT,
    timeoutMs = DEFAULT_DISCOVERY_TIMEOUT_MS,
    targets,
    interfaceProvider = os.networkInterfaces,
    log = console,
  } = {}) {
    this.port = port;
    this.timeoutMs = timeoutMs;
    this.targets = targets;
    this.interfaceProvider = interfaceProvider;
    this.log = log;
    this.scanPromise = null;
    this.active = null;
    this.closed = false;
  }

  targetList() {
    if (typeof this.targets === 'function') {
      try {
        return this.targets() ?? [];
      } catch (error) {
        this.log.warn?.(`cannot enumerate discovery targets: ${String(error?.message ?? error)}`);
        return [];
      }
    }
    if (Array.isArray(this.targets)) return this.targets;
    return defaultDiscoveryTargets(this.port, this.interfaceProvider);
  }

  /**
   * Return one device record per deviceId that answered the query. Concurrent
   * callers share the in-flight scan. A caller that supplies extra unicast
   * targets (manual-IP fallback) waits for any broadcast scan to finish and
   * then performs its own scan including those targets.
   */
  async scan({ timeoutMs = this.timeoutMs, extraTargets = [] } = {}) {
    if (this.closed) return [];
    if (this.scanPromise) {
      if (!Array.isArray(extraTargets) || extraTargets.length === 0) return this.scanPromise;
      try { await this.scanPromise; } catch { /* the next scan starts fresh */ }
      return this.scan({ timeoutMs, extraTargets });
    }
    let promise;
    promise = this.doScan({ timeoutMs, extraTargets }).finally(() => {
      if (this.scanPromise === promise) this.scanPromise = null;
    });
    this.scanPromise = promise;
    return promise;
  }

  doScan({ timeoutMs, extraTargets }) {
    return new Promise((resolve) => {
      let socket;
      try {
        socket = createSocket({ type: 'udp4' });
      } catch (error) {
        this.log.warn?.(`cannot create discovery socket: ${String(error?.message ?? error)}`);
        resolve([]);
        return;
      }

      const nonce = randomBytes(12).toString('hex');
      const query = Buffer.from(JSON.stringify({
        v: PROTOCOL_VERSION,
        type: 'discover',
        protocol: PROTOCOL_ID,
        nonce,
      }), 'utf8');
      const found = new Map();
      const targetMap = new Map();
      for (const target of [...this.targetList(), ...(Array.isArray(extraTargets) ? extraTargets : [])]) {
        if (!target || typeof target.host !== 'string' || !validPort(target.port)) continue;
        targetMap.set(`${target.host}:${target.port}`, target);
      }
      const targets = [...targetMap.values()];
      let finished = false;
      let sendTimer = null;
      let finishTimer = null;

      const clearTimers = () => {
        if (sendTimer) clearTimeout(sendTimer);
        if (finishTimer) clearTimeout(finishTimer);
        sendTimer = null;
        finishTimer = null;
      };

      const finish = () => {
        if (finished) return;
        finished = true;
        clearTimers();
        if (this.active === control) this.active = null;
        try { socket.close(); } catch { /* not bound or already closed */ }
        resolve([...found.values()]);
      };
      const control = { cancel: finish };
      this.active = control;

      socket.on('error', (error) => {
        if (!finished) this.log.warn?.(`discovery socket error: ${String(error?.message ?? error)}`);
        finish();
      });

      socket.on('message', (buffer, rinfo) => {
        let message;
        try {
          message = JSON.parse(buffer.toString('utf8'));
        } catch {
          return;
        }
        const device = parseAnnounce(message, nonce, rinfo);
        if (!device) return;
        found.set(device.deviceId, device);
      });

      const sendToAll = () => {
        if (finished) return;
        for (const target of targets) {
          if (!target || typeof target.host !== 'string' || !validPort(target.port)) continue;
          try {
            socket.send(query, target.port, target.host, (error) => {
              if (error && !finished) {
                this.log.warn?.(`discovery send to ${target.host}:${target.port} failed: ${String(error?.message ?? error)}`);
              }
            });
          } catch (error) {
            this.log.warn?.(`discovery send to ${target.host}:${target.port} failed: ${String(error?.message ?? error)}`);
          }
        }
      };

      socket.bind(0, '0.0.0.0', () => {
        if (finished || this.closed) {
          finish();
          return;
        }
        try {
          socket.setBroadcast(true);
        } catch (error) {
          this.log.warn?.(`cannot enable UDP broadcast: ${String(error?.message ?? error)}`);
        }
        sendToAll();
        sendTimer = setTimeout(sendToAll, Math.min(600, Math.max(100, Math.floor(timeoutMs / 2))));
        finishTimer = setTimeout(finish, timeoutMs);
      });
    });
  }

  close() {
    this.closed = true;
    this.active?.cancel?.();
  }
}
