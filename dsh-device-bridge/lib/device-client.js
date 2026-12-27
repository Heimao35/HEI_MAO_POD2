import net from 'node:net';
import { FrameParser, ProtocolError, encodeMessage, MAX_FRAME_PAYLOAD, PROTOCOL_VERSION } from './frames.js';

const DEFAULT_CONNECT_TIMEOUT_MS = 5_000;
const DEFAULT_AUTH_TIMEOUT_MS = 10_000;
const DEFAULT_PAIR_TIMEOUT_MS = 90_000;
const DEFAULT_UNPAIR_TIMEOUT_MS = 8_000;
const DEFAULT_HEARTBEAT_INTERVAL_MS = 15_000;
const DEFAULT_HEARTBEAT_TIMEOUT_MS = 45_000;

export class DeviceLinkError extends Error {
  constructor(code, message) {
    super(message);
    this.name = 'DeviceLinkError';
    this.code = code;
  }
}

/**
 * PC-side TCP client for protocol v5.
 *
 * The device is the TCP listener. Each connection starts with either a pairing
 * request (unpaired device, user confirmation on the device) or an auth request
 * (already paired), followed by the normal PC-produced view stream.
 */
export class DeviceClient {
  constructor({
    log = console,
    pcName = 'DSH Desktop',
    connectTimeoutMs = DEFAULT_CONNECT_TIMEOUT_MS,
    authTimeoutMs = DEFAULT_AUTH_TIMEOUT_MS,
    pairTimeoutMs = DEFAULT_PAIR_TIMEOUT_MS,
    unpairTimeoutMs = DEFAULT_UNPAIR_TIMEOUT_MS,
    heartbeatIntervalMs = DEFAULT_HEARTBEAT_INTERVAL_MS,
    heartbeatTimeoutMs = DEFAULT_HEARTBEAT_TIMEOUT_MS,
    hooks = {},
  } = {}) {
    this.log = log;
    this.pcName = pcName;
    this.connectTimeoutMs = connectTimeoutMs;
    this.authTimeoutMs = authTimeoutMs;
    this.pairTimeoutMs = pairTimeoutMs;
    this.unpairTimeoutMs = unpairTimeoutMs;
    this.heartbeatIntervalMs = heartbeatIntervalMs;
    this.heartbeatTimeoutMs = heartbeatTimeoutMs;
    this.hooks = hooks;

    this.socket = null;
    this.parser = null;
    this.connected = false;
    this.authenticated = false;
    this.opened = false;
    this.closed = true;
    this.intentionalClose = false;
    this.closeReason = null;
    this.lastSocketError = null;
    this.connectedHost = null;
    this.connectedPort = null;
    this.lastSeenAt = 0;
    // Features are advertised by the device in a successful pair_result or
    // auth_result. They describe optional extensions implemented on top of the
    // current protocol version and are renegotiated on every connection.
    this.features = new Set();

    this.connectTimer = null;
    this.handshakeTimer = null;
    this.heartbeatTimer = null;
    this.connectWaiter = null;
    this.handshake = null;
    this.unpairRequest = null;
  }

  isConnected() {
    return Boolean(this.opened && this.authenticated && this.connected && this.socket && !this.socket.destroyed);
  }

  /** True when the connected device's handshake advertised an optional feature. */
  supports(feature) {
    return typeof feature === 'string' && this.features.has(feature);
  }

  /**
   * Connect and perform the initial handshake.
   * Returns the device's pair_result/auth_result/unpair_result frame on success.
   * Mode `unpair` is the remote-unpair extension and does not
   * authenticate the connection.
   */
  async open({ host, port, mode, token, pcName = this.pcName, timeoutMs }) {
    if (this.socket) throw new DeviceLinkError('already_open', 'client is already open');
    if (mode !== 'pair' && mode !== 'auth' && mode !== 'unpair') {
      throw new DeviceLinkError('invalid_mode', 'mode must be pair, auth or unpair');
    }
    if (typeof host !== 'string' || host.length === 0) throw new DeviceLinkError('invalid_host', 'host is missing');
    if (!Number.isInteger(port) || port < 1 || port > 65535) throw new DeviceLinkError('invalid_port', 'port is invalid');
    if (typeof token !== 'string' || token.length === 0) throw new DeviceLinkError('invalid_token', 'token is missing');
    if (this.closed === false && this.opened) throw new DeviceLinkError('already_open', 'client is already open');

    this.connectedHost = host;
    this.connectedPort = port;
    this.closed = false;
    this.intentionalClose = false;
    this.closeReason = null;
    this.lastSocketError = null;
    this.connected = false;
    this.authenticated = false;
    this.opened = false;
    this.lastSeenAt = Date.now();
    this.features = new Set();
    this.parser = new FrameParser();

    const connectWaiter = Promise.withResolvers();
    this.connectWaiter = connectWaiter;
    this.socket = net.connect({ host, port });
    this.socket.setNoDelay(true);
    this.socket.on('connect', () => this.onConnect());
    this.socket.on('data', (chunk) => this.onData(chunk));
    this.socket.on('error', (error) => this.onSocketError(error));
    this.socket.on('close', () => this.onSocketClose());

    this.connectTimer = setTimeout(() => {
      if (!this.connected) {
        connectWaiter.reject(new DeviceLinkError('connect_timeout', `connection to ${host}:${port} timed out`));
        try { this.socket?.destroy(); } catch { /* ignore */ }
      }
    }, this.connectTimeoutMs);
    this.connectTimer.unref?.();

    try {
      await connectWaiter.promise;
    } catch (error) {
      this.close('connect_failed');
      throw error instanceof DeviceLinkError
        ? error
        : new DeviceLinkError('connect_failed', String(error?.message ?? error));
    } finally {
      if (this.connectWaiter === connectWaiter) this.connectWaiter = null;
    }
    if (this.closed || !this.connected) {
      this.close('connect_failed');
      throw new DeviceLinkError('connect_failed', 'connection closed before the handshake');
    }

    const expected = mode === 'pair' ? 'pair_result' : mode === 'auth' ? 'auth_result' : 'unpair_result';
    const handshakeWaiter = Promise.withResolvers();
    this.handshake = {
      expected,
      mode,
      waiter: handshakeWaiter,
    };
    const handshakeTimeout = Number.isFinite(timeoutMs)
      ? timeoutMs
      : mode === 'pair' ? this.pairTimeoutMs : mode === 'auth' ? this.authTimeoutMs : this.unpairTimeoutMs;
    const timeoutCode = mode === 'pair' ? 'pair_timeout' : mode === 'auth' ? 'auth_timeout' : 'unpair_timeout';
    this.handshakeTimer = setTimeout(() => {
      this.failHandshake(new DeviceLinkError(timeoutCode, 'device did not answer the handshake in time'));
    }, handshakeTimeout);
    this.handshakeTimer.unref?.();

    const request = mode === 'pair'
      ? { v: PROTOCOL_VERSION, type: 'pair', token, pcName }
      : mode === 'auth'
        ? { v: PROTOCOL_VERSION, type: 'auth', token, pcName }
        : { v: PROTOCOL_VERSION, type: 'unpair', token };
    if (!this.write(request)) {
      this.failHandshake(new DeviceLinkError('send_failed', 'could not send the handshake frame'));
    }

    let result;
    try {
      result = await handshakeWaiter.promise;
    } catch (error) {
      this.close('handshake_failed');
      throw error;
    }
    // The device is allowed to close the socket immediately after sending
    // unpair_result; the result frame itself is still authoritative. Pair/auth
    // handshakes, by contrast, must remain connected for the view stream.
    if (mode !== 'unpair' && (this.closed || !this.connected)) {
      this.close('handshake_failed');
      throw new DeviceLinkError('connection_closed', 'connection closed during the handshake');
    }

    this.clearHandshakeTimer();
    this.clearConnectTimer();
    this.lastSeenAt = Date.now();
    if (mode === 'unpair') {
      // A temporary unpair connection has no authenticated display session;
      // the caller reads the result, removes its local record and closes it.
      this.authenticated = false;
      return result;
    }
    this.authenticated = true;
    this.opened = true;
    const advertised = Array.isArray(result?.features) ? result.features : [];
    this.features = new Set(advertised.filter((feature) => (
      typeof feature === 'string' && feature.length > 0 && feature.length <= 64
    )));
    this.startHeartbeat();
    return result;
  }

  /**
   * Send unpair on an already authenticated connection, usually the active
   * display connection. The device may close the socket after responding.
   */
  requestUnpair({ token, timeoutMs = this.unpairTimeoutMs } = {}) {
    if (!this.isConnected()) {
      return Promise.reject(new DeviceLinkError('not_connected', 'device is not connected'));
    }
    if (typeof token !== 'string' || token.length === 0) {
      return Promise.reject(new DeviceLinkError('invalid_token', 'token is missing'));
    }
    if (this.unpairRequest) {
      return Promise.reject(new DeviceLinkError('unpair_in_progress', 'an unpair request is already pending'));
    }
    const waiter = Promise.withResolvers();
    const request = { waiter, timer: null };
    this.unpairRequest = request;
    request.timer = setTimeout(() => {
      this.settleUnpair(new DeviceLinkError('unpair_timeout', 'device did not answer the unpair request in time'));
    }, timeoutMs);
    request.timer.unref?.();
    if (!this.write({ v: PROTOCOL_VERSION, type: 'unpair', token })) {
      this.settleUnpair(new DeviceLinkError('send_failed', 'could not send the unpair frame'));
    }
    return waiter.promise;
  }

  close(reason = 'client_closed') {
    if (!this.socket) {
      this.closed = true;
      return;
    }
    if (this.closed && this.socket.destroyed) return;
    this.intentionalClose = true;
    this.closeReason = reason;
    this.settleUnpair(new DeviceLinkError('connection_closed', 'connection closed while waiting for unpair_result'));
    this.clearTimers();
    try { this.socket.destroy(); } catch { /* ignore */ }
  }

  send(message) {
    if (!this.isConnected()) return false;
    return this.write(message);
  }

  write(message) {
    if (!this.socket || this.socket.destroyed) return false;
    let frame;
    try {
      frame = encodeMessage(message);
      if (frame.length - 4 > MAX_FRAME_PAYLOAD) {
        this.log.warn?.(`refusing oversized device frame (${frame.length - 4} bytes)`);
        return false;
      }
    } catch (error) {
      this.log.warn?.(`cannot encode device frame: ${String(error?.message ?? error)}`);
      return false;
    }
    try {
      this.socket.write(frame);
      return true;
    } catch (error) {
      this.log.warn?.(`cannot write device frame: ${String(error?.message ?? error)}`);
      return false;
    }
  }

  onConnect() {
    this.connected = true;
    this.clearConnectTimer();
    this.connectWaiter?.resolve();
  }

  onData(chunk) {
    if (this.closed) return;
    this.lastSeenAt = Date.now();
    let messages;
    try {
      messages = this.parser.push(chunk);
    } catch (error) {
      const code = error instanceof ProtocolError ? error.code : 'protocol_error';
      this.log.warn?.(`device frame error: ${String(error?.message ?? error)}`);
      this.failHandshake(new DeviceLinkError(code, 'invalid frame from device'));
      this.close('protocol_error');
      return;
    }
    for (const message of messages) {
      if (this.closed) return;
      this.handleMessage(message);
    }
  }

  handleMessage(message) {
    if (!message || typeof message !== 'object' || Array.isArray(message)) {
      this.failHandshake(new DeviceLinkError('invalid_message', 'device sent a non-object message'));
      this.close('protocol_error');
      return;
    }
    if (message.v !== PROTOCOL_VERSION) {
      this.failHandshake(new DeviceLinkError('unsupported_protocol', `device uses protocol version ${String(message.v)}`));
      this.close('protocol_error');
      return;
    }

    if (this.handshake) {
      if (message.type === 'error') {
        this.failHandshake(new DeviceLinkError(String(message.code ?? 'device_error'), String(message.message ?? 'device reported an error')));
        return;
      }
      if (message.type !== this.handshake.expected) {
        this.failHandshake(new DeviceLinkError('unexpected_message', `expected ${this.handshake.expected}, got ${String(message.type)}`));
        return;
      }
      if (message.ok !== true) {
        const reason = typeof message.reason === 'string' && message.reason
          ? message.reason
          : (this.handshake.mode === 'pair' ? 'pair_denied' : this.handshake.mode === 'auth' ? 'auth_failed' : 'unpair_failed');
        this.failHandshake(new DeviceLinkError(reason, reason));
        return;
      }
      this.resolveHandshake(message);
      return;
    }

    if (!this.authenticated) {
      this.log.warn?.(`ignoring ${String(message.type)} before authentication`);
      return;
    }

    if (this.unpairRequest) {
      if (message.type === 'unpair_result') {
        if (message.ok === true) {
          this.settleUnpair(null, message);
        } else {
          const reason = typeof message.reason === 'string' && message.reason ? message.reason : 'unpair_failed';
          this.settleUnpair(new DeviceLinkError(reason, reason));
        }
        return;
      }
      if (message.type === 'error') {
        this.settleUnpair(new DeviceLinkError(
          String(message.code ?? 'device_error'),
          String(message.message ?? 'device reported an error'),
        ));
        return;
      }
    }

    if (message.type === 'pong') return;
    if (message.type === 'page_request') {
      this.callHook('onPageRequest', message);
      return;
    }
    if (message.type === 'approval') {
      this.callHook('onApproval', message);
      return;
    }
    if (message.type === 'question_answer') {
      this.callHook('onQuestionAnswer', message);
      return;
    }
    if (message.type === 'stop') {
      this.callHook('onStop', message);
      return;
    }
    if (message.type === 'voice_begin') {
      this.callHook('onVoiceBegin', message);
      return;
    }
    if (message.type === 'voice_chunk') {
      this.callHook('onVoiceChunk', message);
      return;
    }
    if (message.type === 'voice_end') {
      this.callHook('onVoiceEnd', message);
      return;
    }
    if (message.type === 'prompt') {
      this.callHook('onPrompt', message);
      return;
    }
    if (message.type === 'error') {
      this.callHook('onError', new DeviceLinkError(String(message.code ?? 'device_error'), String(message.message ?? 'device reported an error')));
      return;
    }
    this.log.warn?.(`unsupported message type from device: ${String(message.type)}`);
  }

  resolveHandshake(message) {
    const handshake = this.handshake;
    if (!handshake) return;
    this.handshake = null;
    this.clearHandshakeTimer();
    handshake.waiter.resolve(message);
  }

  failHandshake(error) {
    const handshake = this.handshake;
    if (!handshake) return;
    this.handshake = null;
    this.clearHandshakeTimer();
    handshake.waiter.reject(error);
  }

  settleUnpair(error, message) {
    const request = this.unpairRequest;
    if (!request) return;
    this.unpairRequest = null;
    if (request.timer) {
      clearTimeout(request.timer);
      request.timer = null;
    }
    if (error) request.waiter.reject(error);
    else request.waiter.resolve(message);
  }

  onSocketError(error) {
    this.lastSocketError = error;
    if (!this.connected) {
      this.connectWaiter?.reject(new DeviceLinkError('connect_failed', String(error?.message ?? error)));
      return;
    }
    if (!this.intentionalClose) {
      this.log.warn?.(`device connection error: ${String(error?.message ?? error)}`);
    }
  }

  onSocketClose() {
    const wasOpened = this.opened;
    const wasIntentional = this.intentionalClose;
    const reason = this.intentionalClose
      ? (this.closeReason ?? 'client_closed')
      : (this.lastSocketError ? `socket_error:${String(this.lastSocketError.message ?? this.lastSocketError)}` : 'connection_closed');
    this.connected = false;
    this.authenticated = false;
    this.opened = false;
    this.closed = true;
    this.clearTimers();
    const connectWaiter = this.connectWaiter;
    this.connectWaiter = null;
    connectWaiter?.reject(new DeviceLinkError('connect_failed', 'connection closed before it was established'));
    this.failHandshake(new DeviceLinkError('connection_closed', 'connection closed during handshake'));
    this.settleUnpair(new DeviceLinkError('connection_closed', 'connection closed while waiting for unpair_result'));
    if (wasOpened && !wasIntentional) this.log.info?.('device connection closed');
    if (wasOpened) this.callHook('onClosed', reason);
  }

  startHeartbeat() {
    this.clearHeartbeat();
    this.heartbeatTimer = setInterval(() => {
      if (!this.isConnected()) return;
      if (Date.now() - this.lastSeenAt > this.heartbeatTimeoutMs) {
        this.log.warn?.('device heartbeat timed out');
        this.close('heartbeat_timeout');
        return;
      }
      if (!this.write({ v: PROTOCOL_VERSION, type: 'ping', t: Date.now() })) {
        this.close('ping_failed');
      }
    }, this.heartbeatIntervalMs);
    this.heartbeatTimer.unref?.();
  }

  clearConnectTimer() {
    if (this.connectTimer) {
      clearTimeout(this.connectTimer);
      this.connectTimer = null;
    }
  }

  clearHandshakeTimer() {
    if (this.handshakeTimer) {
      clearTimeout(this.handshakeTimer);
      this.handshakeTimer = null;
    }
  }

  clearHeartbeat() {
    if (this.heartbeatTimer) {
      clearInterval(this.heartbeatTimer);
      this.heartbeatTimer = null;
    }
  }

  clearTimers() {
    this.clearConnectTimer();
    this.clearHandshakeTimer();
    this.clearHeartbeat();
    if (this.unpairRequest?.timer) {
      clearTimeout(this.unpairRequest.timer);
      this.unpairRequest.timer = null;
    }
  }

  callHook(name, ...args) {
    const hook = this.hooks[name];
    if (typeof hook !== 'function') return;
    try {
      hook(...args);
    } catch (error) {
      this.log.warn?.(`device client hook ${name} failed: ${String(error?.message ?? error)}`);
    }
  }
}
