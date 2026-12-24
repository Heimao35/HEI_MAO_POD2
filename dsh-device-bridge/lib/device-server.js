import os from 'node:os';
import net from 'node:net';
import { FrameParser, ProtocolError, encodeMessage, MAX_FRAME_PAYLOAD, PROTOCOL_VERSION } from './frames.js';

const DEFAULT_HEARTBEAT_MS = 15_000;
const DEFAULT_HEARTBEAT_TIMEOUT_MS = 45_000;
const DEFAULT_AUTH_TIMEOUT_MS = 10_000;
const MAX_UNAUTHENTICATED = 12;
const FAILURE_WINDOW_MS = 60_000;
const MAX_FAILURES = 8;

/**
 * Plain-TCP endpoint for one paired device (simple LAN mode).
 *
 * There is no transport encryption or server certificate. Pairing still uses
 * a one-time six-digit code, then a per-device token issued at pairing time.
 * Only one authenticated device is active; a verified reconnect replaces the
 * previous socket, which is how a device recovers from a half-open link.
 */
export class DeviceServer {
  constructor({
    host = '0.0.0.0',
    port = 47_321,
    pairing,
    log = console,
    heartbeatIntervalMs = DEFAULT_HEARTBEAT_MS,
    heartbeatTimeoutMs = DEFAULT_HEARTBEAT_TIMEOUT_MS,
    authTimeoutMs = DEFAULT_AUTH_TIMEOUT_MS,
    serverName = os.hostname(),
    hooks = {},
  }) {
    this.host = host;
    this.port = port;
    this.pairing = pairing;
    this.log = log;
    this.heartbeatIntervalMs = heartbeatIntervalMs;
    this.heartbeatTimeoutMs = heartbeatTimeoutMs;
    this.authTimeoutMs = authTimeoutMs;
    this.serverName = serverName;
    this.hooks = hooks;
    this.server = null;
    this.active = null;
    this.connections = new Set();
    this.pingTimer = null;
    this.stopped = false;
    this.failures = new Map();
    this.actualPort = port;
  }

  async start() {
    if (this.server) return this.actualPort;
    this.stopped = false;
    const server = net.createServer((socket) => this.onConnection(socket));
    this.server = server;
    server.on('error', (error) => {
      if (!this.stopped) this.log.warn?.(`device server error: ${String(error?.message ?? error)}`);
    });
    await new Promise((resolve, reject) => {
      const onError = (error) => reject(error);
      server.once('error', onError);
      server.listen(this.port, this.host, () => {
        server.off('error', onError);
        resolve();
      });
    });
    const address = server.address();
    this.actualPort = typeof address === 'object' && address ? address.port : this.port;
    this.pingTimer = setInterval(() => this.heartbeat(), this.heartbeatIntervalMs);
    this.pingTimer.unref?.();
    return this.actualPort;
  }

  async stop() {
    this.stopped = true;
    if (this.pingTimer) {
      clearInterval(this.pingTimer);
      this.pingTimer = null;
    }
    for (const conn of [...this.connections]) {
      this.clearConnectionTimers(conn);
      conn.closed = true;
      try { conn.socket.destroy(); } catch { /* already closed */ }
    }
    this.connections.clear();
    this.active = null;
    const server = this.server;
    this.server = null;
    if (server) {
      await new Promise((resolve) => server.close(() => resolve()));
    }
  }

  isConnected() {
    return this.active !== null && this.active.authenticated === true;
  }

  getActiveDevice() {
    return this.active?.device ?? null;
  }

  getActiveConnection() {
    return this.active;
  }

  /** Actively close the authenticated device and notify the controller. */
  dropActive(reason = 'revoked') {
    const active = this.active;
    if (!active) return;
    this.active = null;
    active.retired = true;
    active.authenticated = false;
    this.clearConnectionTimers(active);
    if (!this.stopped) this.safeHook('onDisconnected', { device: active.device, reason });
    try { active.socket.end(); } catch { /* ignore */ }
    this.log.info?.(`device connection closed (${reason})`);
  }

  send(message) {
    const active = this.active;
    if (!active || !active.authenticated || active.closed) return false;
    return this.write(active, message);
  }

  sendError(conn, code, detail = '') {
    return this.write(conn, {
      v: PROTOCOL_VERSION,
      type: 'error',
      code,
      ...(detail ? { message: detail } : {}),
    });
  }

  write(conn, message) {
    if (!conn || conn.closed) return false;
    let frame;
    try {
      frame = encodeMessage(message);
    } catch (error) {
      this.log.warn?.(`cannot encode device frame: ${String(error?.message ?? error)}`);
      return false;
    }
    try {
      conn.socket.write(frame);
      return true;
    } catch (error) {
      this.log.warn?.(`cannot write device frame: ${String(error?.message ?? error)}`);
      return false;
    }
  }

  onConnection(socket) {
    if (this.stopped) {
      socket.destroy();
      return;
    }
    if (this.connections.size >= MAX_UNAUTHENTICATED) {
      socket.destroy();
      return;
    }
    const conn = {
      socket,
      authenticated: false,
      device: null,
      parser: new FrameParser(),
      lastSeen: Date.now(),
      connectedAt: Date.now(),
      authTimer: null,
      closed: false,
      retired: false,
      superseded: false,
      remoteAddress: socket.remoteAddress ?? '',
      remotePort: socket.remotePort ?? 0,
    };
    this.connections.add(conn);
    socket.setNoDelay(true);
    conn.authTimer = setTimeout(() => {
      if (!conn.authenticated && !conn.closed) {
        this.write(conn, { v: PROTOCOL_VERSION, type: 'error', code: 'auth_timeout', message: 'authentication did not start in time' });
        conn.socket.end();
      }
    }, this.authTimeoutMs);
    conn.authTimer.unref?.();

    socket.on('data', (chunk) => this.onData(conn, chunk));
    socket.on('error', (error) => {
      if (!conn.closed) this.log.warn?.(`device connection error: ${String(error?.message ?? error)}`);
    });
    socket.on('close', () => this.onClose(conn));
  }

  onData(conn, chunk) {
    if (conn.closed || conn.retired) return;
    conn.lastSeen = Date.now();
    if (conn.authenticated && conn !== this.active) {
      // A replaced connection may still deliver a final data event. Never let
      // it act while another connection owns the device session.
      return;
    }
    let messages;
    try {
      messages = conn.parser.push(chunk);
    } catch (error) {
      const code = error instanceof ProtocolError ? error.code : 'protocol_error';
      this.log.warn?.(`device protocol error: ${String(error?.message ?? error)}`);
      this.write(conn, { v: PROTOCOL_VERSION, type: 'error', code, message: 'invalid device frame' });
      try { conn.socket.end(); } catch { /* ignore */ }
      return;
    }
    for (const message of messages) {
      if (conn.closed || conn.retired) return;
      try {
        this.handleMessage(conn, message);
      } catch (error) {
        this.log.warn?.(`device message handler failed: ${String(error?.message ?? error)}`);
        this.write(conn, { v: PROTOCOL_VERSION, type: 'error', code: 'internal', message: 'internal device bridge error' });
      }
    }
  }

  handleMessage(conn, message) {
    if (conn.closed || conn.retired) return;
    if (message.v !== PROTOCOL_VERSION) {
      this.write(conn, {
        v: PROTOCOL_VERSION,
        type: 'error',
        code: 'unsupported_protocol',
        message: `protocol version must be ${PROTOCOL_VERSION}`,
      });
      try { conn.socket.end(); } catch { /* ignore */ }
      return;
    }
    if (!conn.authenticated) {
      if (message.type === 'pair') return this.handlePair(conn, message);
      if (message.type === 'auth') return this.handleAuth(conn, message);
      this.write(conn, { v: PROTOCOL_VERSION, type: 'error', code: 'auth_required', message: 'pair or auth is required first' });
      try { conn.socket.end(); } catch { /* ignore */ }
      return;
    }
    if (message.type === 'pong') return;
    if (message.type === 'approval') {
      this.safeHook('onApproval', message, conn);
      return;
    }
    if (message.type === 'stop') {
      this.safeHook('onStop', message, conn);
      return;
    }
    this.write(conn, { v: PROTOCOL_VERSION, type: 'error', code: 'unsupported_type', message: `unsupported message type: ${String(message.type)}` });
  }

  safeHook(name, ...args) {
    const hook = this.hooks[name];
    if (typeof hook !== 'function') return;
    try {
      hook(...args);
    } catch (error) {
      this.log.warn?.(`device hook ${name} failed: ${String(error?.message ?? error)}`);
    }
  }

  handlePair(conn, message) {
    if (this.rateLimited(conn.remoteAddress)) {
      this.failAuth(conn, 'rate_limited', 'too many failed pairing or authentication attempts');
      return;
    }
    let result;
    try {
      result = this.pairing.pair(message.deviceId, message.deviceName, message.code);
    } catch (error) {
      this.noteFailure(conn.remoteAddress);
      this.failAuth(conn, error?.code ?? 'pairing_failed', String(error?.message ?? error));
      return;
    }
    this.clearFailures(conn.remoteAddress);
    this.adoptConnection(conn, result.device, result.token);
  }

  handleAuth(conn, message) {
    if (this.rateLimited(conn.remoteAddress)) {
      this.failAuth(conn, 'rate_limited', 'too many failed pairing or authentication attempts');
      return;
    }
    let device;
    try {
      device = this.pairing.authenticate(message.deviceId, message.token);
    } catch (error) {
      this.noteFailure(conn.remoteAddress);
      this.failAuth(conn, error?.code ?? 'auth_failed', String(error?.message ?? error));
      return;
    }
    this.clearFailures(conn.remoteAddress);
    this.adoptConnection(conn, device);
  }

  adoptConnection(conn, device, newToken) {
    const previous = this.active;
    if (previous && previous !== conn && previous.device?.id !== device.id) {
      this.write(conn, { v: PROTOCOL_VERSION, type: 'error', code: 'busy', message: 'another device is already connected' });
      try { conn.socket.end(); } catch { /* ignore */ }
      return;
    }
    if (previous && previous !== conn) {
      previous.superseded = true;
      try { previous.socket.end(); } catch { /* ignore */ }
    }
    if (conn.authTimer) {
      clearTimeout(conn.authTimer);
      conn.authTimer = null;
    }
    conn.authenticated = true;
    conn.device = device;
    conn.connectedAt = Date.now();
    conn.lastSeen = Date.now();
    this.active = conn;

    const welcome = {
      v: PROTOCOL_VERSION,
      type: 'welcome',
      protocol: `dsh-device-bridge/${PROTOCOL_VERSION}`,
      deviceId: device.id,
      deviceName: device.name,
      serverName: this.serverName,
      heartbeatSec: this.heartbeatIntervalMs / 1000,
      maxFramePayload: MAX_FRAME_PAYLOAD,
      approvalTakeover: true,
      ...(newToken ? { token: newToken } : {}),
    };
    if (!this.write(conn, welcome)) {
      try { conn.socket.end(); } catch { /* ignore */ }
      return;
    }
    this.safeHook('onConnected', {
      device,
      connection: conn,
      newPair: Boolean(newToken),
      replaced: Boolean(previous && previous !== conn),
    });
  }

  failAuth(conn, code, message) {
    this.write(conn, { v: PROTOCOL_VERSION, type: 'error', code, message });
    try { conn.socket.end(); } catch { /* ignore */ }
  }

  onClose(conn) {
    if (conn.closed) return;
    conn.closed = true;
    this.clearConnectionTimers(conn);
    this.connections.delete(conn);
    if (this.active === conn) {
      const device = conn.device;
      this.active = null;
      if (!this.stopped && !conn.superseded) {
        this.safeHook('onDisconnected', { device, reason: 'connection_closed' });
      }
    }
  }

  clearConnectionTimers(conn) {
    if (conn.authTimer) {
      clearTimeout(conn.authTimer);
      conn.authTimer = null;
    }
  }

  heartbeat() {
    const active = this.active;
    if (!active || !active.authenticated || active.closed) return;
    if (Date.now() - active.lastSeen > this.heartbeatTimeoutMs) {
      this.log.warn?.('device heartbeat timed out; closing the connection');
      try { active.socket.destroy(); } catch { /* ignore */ }
      return;
    }
    this.write(active, { v: PROTOCOL_VERSION, type: 'ping', t: Date.now() });
  }

  rateLimited(remoteAddress) {
    const record = this.failures.get(remoteAddress);
    if (!record) return false;
    if (Date.now() - record.startedAt > FAILURE_WINDOW_MS) {
      this.failures.delete(remoteAddress);
      return false;
    }
    return record.count >= MAX_FAILURES;
  }

  noteFailure(remoteAddress) {
    const now = Date.now();
    let record = this.failures.get(remoteAddress);
    if (!record || now - record.startedAt > FAILURE_WINDOW_MS) {
      record = { count: 0, startedAt: now };
      this.failures.set(remoteAddress, record);
    }
    record.count += 1;
  }

  clearFailures(remoteAddress) {
    this.failures.delete(remoteAddress);
  }
}
