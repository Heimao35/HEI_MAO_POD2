import os from 'node:os';
import path from 'node:path';
import fs from 'node:fs';
import { randomBytes } from 'node:crypto';
import { PairingStore, cleanDeviceName } from './pairing.js';
import { DiscoveryClient, DEFAULT_DISCOVERY_PORT } from './discovery.js';
import { DeviceClient, DeviceLinkError } from './device-client.js';
import { SessionMirror } from './session-mirror.js';
import { ApprovalBroker } from './approval-broker.js';
import { AdminServer } from './admin-server.js';
import { encodeMessage, MAX_FRAME_PAYLOAD, PROTOCOL_VERSION } from './frames.js';
import { boundedText, sanitizeText, oneLine } from './text.js';

const APPROVAL_TEXT_MAX = 2000;
const APPROVAL_REASON_MAX = 800;
const APPROVAL_CWD_MAX = 500;
const APPROVAL_TOOL_MAX = 96;

export class BridgeError extends Error {
  constructor(code, message) {
    super(message);
    this.name = 'BridgeError';
    this.code = code;
  }
}

function safeErrorMessage(error, max = 400) {
  const text = error instanceof Error ? error.message : String(error ?? '');
  return boundedText(oneLine(text, max), max).text;
}

/**
 * Host-side orchestration for one paired display device.
 *
 * Protocol v3 keeps the device as the TCP listener (the thin display side)
 * while this PC plugin discovers devices over UDP, opens the TCP connection,
 * optionally pairs after the device's on-screen confirmation, and sends the
 * normal DSH view stream. The PC plugin never listens on the LAN TCP port.
 */
export class DeviceBridge {
  constructor({
    ctx,
    dataDir,
    discoveryPort = DEFAULT_DISCOVERY_PORT,
    adminPort = 47_322,
    pcName = os.hostname(),
    log = console,
    adminToken = randomBytes(24).toString('base64url'),
    discovery,
    clientFactory,
    autoReconnect = true,
    reconnectIntervalMs = 2_000,
    searchTimeoutMs = 1_500,
    pairTimeoutMs = 90_000,
    authTimeoutMs = 10_000,
    heartbeatIntervalMs = 15_000,
    heartbeatTimeoutMs = 45_000,
  }) {
    this.ctx = ctx;
    this.dataDir = dataDir;
    this.log = log;
    this.pcName = cleanDeviceName(pcName) ?? 'DSH Desktop';
    this.closed = false;
    this.started = false;
    this.startPromise = null;
    this.adminPort = adminPort;
    this.discoveryPort = discoveryPort;
    this.autoReconnect = autoReconnect;
    this.reconnectIntervalMs = reconnectIntervalMs;
    this.searchTimeoutMs = searchTimeoutMs;
    this.pairTimeoutMs = pairTimeoutMs;
    this.authTimeoutMs = authTimeoutMs;
    this.heartbeatIntervalMs = heartbeatIntervalMs;
    this.heartbeatTimeoutMs = heartbeatTimeoutMs;
    this.outSeq = 0;
    this.warnedRootFallback = false;

    this.currentClient = null;
    this.pendingClient = null;
    this.pairingInProgress = null;
    this.pairingGeneration = 0;
    this.discovered = [];
    this.lastDiscoveryAt = null;
    this.discoveryError = null;
    this.lastPairError = null;
    this.connectionError = null;
    this.needsRepair = false;
    this.reconnectTimer = null;
    this.reconnectBusy = false;

    fs.mkdirSync(dataDir, { recursive: true });
    this.pairing = new PairingStore({
      file: path.join(dataDir, 'pairings.json'),
      log,
    });
    this.discovery = discovery ?? new DiscoveryClient({ port: discoveryPort, log });
    this.discoveryPort = this.discovery.port;
    this.connectionStatus = this.pairing.device ? 'searching' : 'unpaired';
    this.clientFactory = clientFactory ?? ((options) => new DeviceClient(options));
    this.mirror = new SessionMirror({
      getTitle: (session) => this.getSessionTitle(session),
      log,
      hooks: {},
    });
    this.broker = new ApprovalBroker({
      isDeviceReady: () => this.isDeviceConnected(),
      isCurrentSession: (sessionId) => this.mirror.isCurrent(sessionId),
      buildPrompt: (request, sessionId) => this.buildApprovalPrompt(request, sessionId),
      sendPrompt: (prompt) => this.sendPrompt(prompt),
      closePrompt: (id, outcome) => this.sendCloseApproval(id, outcome),
      log,
    });
    this.mirror.hooks = {
      onBeforeSessionChange: () => {
        void this.broker.delegateAll('session_changed');
      },
      onReset: () => {
        this.sendCurrentView();
      },
      onOps: (ops) => {
        this.sendOps(ops);
      },
    };
    this.admin = new AdminServer({
      port: adminPort,
      token: adminToken,
      bridge: this,
      log,
    });
  }

  // ------------------------------------------------------------------
  // Lifecycle
  // ------------------------------------------------------------------

  start() {
    if (this.startPromise) return this.startPromise;
    this.startPromise = this.doStart();
    return this.startPromise;
  }

  async doStart() {
    if (this.closed) throw new Error('bridge is closed');
    this.started = true;
    try {
      const url = await this.admin.start();
      this.log.info?.(`local admin page: ${url}`);
      try {
        fs.writeFileSync(path.join(this.dataDir, 'admin-url.txt'), `${url}\n`, { encoding: 'utf8', mode: 0o600 });
      } catch (error) {
        this.log.warn?.(`cannot write admin-url.txt: ${String(error?.message ?? error)}`);
      }
    } catch (error) {
      this.log.warn?.(`local admin server did not start: ${String(error?.message ?? error)}`);
    }
    this.log.info?.(`device discovery uses UDP port ${this.discoveryPort}; this PC connects to the device's announced TCP port`);
    this.log.info?.(`bridge data directory: ${this.dataDir}`);
    if (this.pairing.device) {
      this.connectionStatus = 'searching';
      this.scheduleReconnect(0);
    }
  }

  async close() {
    if (this.closed) return;
    this.closed = true;
    this.autoReconnect = false;
    if (this.startPromise) {
      try { await this.startPromise; } catch { /* startup failure already logged */ }
    }
    if (this.reconnectTimer) {
      clearTimeout(this.reconnectTimer);
      this.reconnectTimer = null;
    }
    if (this.pairingInProgress) {
      try { this.pairingInProgress.client?.close('bridge_closed'); } catch { /* ignore */ }
      this.pairingInProgress = null;
    }
    try { this.pendingClient?.close('bridge_closed'); } catch { /* ignore */ }
    this.pendingClient = null;
    try { this.currentClient?.close('bridge_closed'); } catch { /* ignore */ }
    this.currentClient = null;
    try { this.discovery.close(); } catch { /* ignore */ }
    try {
      await this.broker.close();
    } catch (error) {
      this.log.warn?.(`approval shutdown failed: ${String(error?.message ?? error)}`);
    }
    try {
      await this.admin.stop();
    } catch (error) {
      this.log.warn?.(`admin server shutdown failed: ${String(error?.message ?? error)}`);
    }
  }

  // ------------------------------------------------------------------
  // DSH event intake
  // ------------------------------------------------------------------

  isRootAgent(agent) {
    const service = this.ctx?.get?.('agents');
    if (service && typeof service.roots === 'function') {
      try {
        const roots = service.roots();
        return roots.some((root) => root === agent || (root?.id && root.id === agent?.id));
      } catch (error) {
        this.log.warn?.(`cannot inspect live root agents: ${String(error?.message ?? error)}`);
      }
    }
    if (!this.warnedRootFallback) {
      this.warnedRootFallback = true;
      this.log.warn?.('agents.roots() is unavailable; accepting agent lifecycle events without root filtering');
    }
    return true;
  }

  seedAgents(agents) {
    if (this.closed) return;
    this.mirror.seedAgents(agents);
  }

  observeAgentCreated(payload) {
    if (this.closed) return;
    const agent = payload?.agent;
    if (!agent || !this.isRootAgent(agent)) return;
    this.mirror.handleAgentCreated(agent);
  }

  observeAgentStatus(payload) {
    if (this.closed) return;
    const agent = payload?.agent;
    if (!agent || !this.isRootAgent(agent)) return;
    const id = agent.session?.id ?? agent.id;
    if (id && !this.mirror.sessions.has(id)) this.mirror.addAgent(agent, { select: true });
    this.mirror.handleAgentStatus(agent, payload.status);
  }

  observeAgentError(payload) {
    if (this.closed) return;
    const agent = payload?.agent;
    if (!agent || !this.isRootAgent(agent)) return;
    this.mirror.handleAgentError(agent, payload.error);
  }

  observeAgentDisposed(payload) {
    if (this.closed) return;
    const agent = payload?.agent;
    if (agent && this.mirror.sessions.has(agent.session?.id ?? agent.id)) {
      this.mirror.handleAgentDisposed(agent);
    }
  }

  observeSessionEvent(session, event) {
    if (this.closed) return;
    this.mirror.handleSessionEvent(session, event);
  }

  observeSessionDisposed(session) {
    if (this.closed) return;
    this.mirror.handleSessionDisposed(session);
  }

  handleApproval(request, next) {
    if (this.closed) return next();
    return this.broker.handleRequest(request, next);
  }

  getSessionTitle(session) {
    const service = this.ctx?.get?.('sessionTitle');
    if (service && typeof service.get === 'function') {
      try {
        return service.get(session);
      } catch {
        return null;
      }
    }
    return null;
  }

  // ------------------------------------------------------------------
  // Discovery, pairing and reconnect
  // ------------------------------------------------------------------

  isDeviceConnected() {
    return Boolean(this.currentClient?.isConnected?.());
  }

  scheduleReconnect(delay = this.reconnectIntervalMs) {
    if (this.closed || !this.autoReconnect || !this.pairing.device
      || this.currentClient || this.pairingInProgress || this.needsRepair
      || this.reconnectTimer || this.reconnectBusy) return;
    this.reconnectTimer = setTimeout(() => {
      this.reconnectTimer = null;
      void this.reconnectOnce();
    }, Math.max(0, delay));
    this.reconnectTimer.unref?.();
  }

  async searchDevices({ timeoutMs = this.searchTimeoutMs, host } = {}) {
    if (this.closed) return [];
    try {
      const extraTargets = typeof host === 'string' && host.length > 0
        ? [{ host, port: this.discoveryPort }]
        : [];
      const devices = await this.discovery.scan({ timeoutMs, extraTargets });
      if (this.closed) return [];
      this.discovered = devices;
      this.lastDiscoveryAt = Date.now();
      this.discoveryError = null;
      const record = this.pairing.publicDevice();
      if (record) {
        const mine = devices.find((device) => device.deviceId === record.id);
        if (mine) {
          this.pairing.updateEndpoint(mine.host, mine.tcpPort);
          this.pairing.updateDeviceName(mine.deviceName);
          if (!mine.paired) {
            this.needsRepair = true;
            if (this.connectionStatus === 'searching') this.connectionStatus = 'needs_repair';
            this.connectionError = '设备已经解除配对；请删除本机配对记录后重新搜索并配对';
          }
        }
      }
      return this.discovered;
    } catch (error) {
      this.discoveryError = safeErrorMessage(error);
      this.log.warn?.(`device discovery failed: ${String(error?.message ?? error)}`);
      return this.discovered;
    }
  }

  clientOptions(clientRef) {
    return {
      log: this.log,
      pcName: this.pcName,
      authTimeoutMs: this.authTimeoutMs,
      pairTimeoutMs: this.pairTimeoutMs,
      heartbeatIntervalMs: this.heartbeatIntervalMs,
      heartbeatTimeoutMs: this.heartbeatTimeoutMs,
      hooks: {
        onApproval: (message) => this.handleDeviceApproval(clientRef(), message),
        onStop: (message) => this.handleDeviceStop(clientRef(), message),
        onClosed: (reason) => this.handleClientClosed(clientRef(), reason),
        onError: (error) => this.log.warn?.(`device reported ${String(error?.code ?? 'error')}: ${String(error?.message ?? error)}`),
      },
    };
  }

  createClient() {
    let client;
    client = this.clientFactory(this.clientOptions(() => client));
    return client;
  }

  async reconnectOnce() {
    if (this.closed || this.reconnectBusy || !this.autoReconnect) return;
    const generation = this.pairingGeneration;
    const initial = this.pairing.publicDevice();
    if (!initial || this.currentClient || this.pairingInProgress || this.needsRepair) return;
    this.reconnectBusy = true;
    let client = null;
    try {
      this.connectionStatus = 'searching';
      this.connectionError = null;
      const devices = await this.searchDevices({ timeoutMs: this.searchTimeoutMs });
      if (this.closed || generation !== this.pairingGeneration || !this.pairing.device) return;
      const target = devices.find((device) => device.deviceId === initial.id);
      if (!target) return;
      if (!target.paired) {
        this.needsRepair = true;
        this.connectionStatus = 'needs_repair';
        this.connectionError = '设备已经解除配对；请删除本机配对记录后重新搜索并配对';
        this.log.info?.('device reports that it is no longer paired; automatic reconnect stopped');
        return;
      }
      this.connectionStatus = 'connecting';
      this.connectionError = null;
      client = this.createClient();
      this.pendingClient = client;
      await client.open({
        host: target.host,
        port: target.tcpPort,
        mode: 'auth',
        token: this.pairing.getToken(),
        timeoutMs: this.authTimeoutMs,
      });
      this.pendingClient = null;
      if (this.closed || generation !== this.pairingGeneration || !this.pairing.device) {
        client.close('pairing_changed');
        return;
      }
      if (this.currentClient) {
        client.close('superseded');
        return;
      }
      this.attachClient(client, target);
      client = null;
    } catch (error) {
      this.pendingClient = null;
      if (client) {
        try { client.close('connect_failed'); } catch { /* ignore */ }
      }
      if (this.closed || generation !== this.pairingGeneration || !this.pairing.device) return;
      if (error instanceof DeviceLinkError
        && (error.code === 'auth_failed' || error.code === 'not_paired' || error.code === 'already_paired')) {
        this.needsRepair = true;
        this.connectionStatus = 'needs_repair';
        this.connectionError = '设备拒绝认证；请先在设备上解除配对，再删除本机配对记录并重新配对';
        this.log.warn?.(`device authentication failed: ${String(error.code)}`);
        return;
      }
      this.connectionStatus = 'searching';
      this.connectionError = safeErrorMessage(error);
    } finally {
      this.reconnectBusy = false;
      if (!this.closed && this.autoReconnect) this.scheduleReconnect();
    }
  }

  startPairing(deviceId) {
    if (this.closed) throw new BridgeError('closed', 'bridge is closed');
    if (this.pairing.device) throw new BridgeError('already_paired', 'this PC already has a paired device; remove the local pairing first');
    if (this.pairingInProgress) throw new BridgeError('pairing_in_progress', 'a pairing request is already in progress');
    if (typeof deviceId !== 'string' || deviceId.length === 0) throw new BridgeError('invalid_device_id', 'deviceId is missing');
    const target = this.discovered.find((device) => device.deviceId === deviceId);
    if (!target) throw new BridgeError('device_not_found', 'the device is no longer in the search results');
    if (target.paired) throw new BridgeError('device_already_paired', 'the device is already paired to a PC; unpair it on the device first');
    if (!target.pairingOpen) throw new BridgeError('device_not_pairing', 'the device is not currently open for pairing');
    const job = {
      deviceId: target.deviceId,
      deviceName: target.deviceName,
      host: target.host,
      tcpPort: target.tcpPort,
      token: randomBytes(32).toString('base64url'),
      startedAt: Date.now(),
      client: null,
    };
    this.pairingInProgress = job;
    this.connectionStatus = 'pairing';
    this.connectionError = null;
    this.lastPairError = null;
    this.needsRepair = false;
    void this.performPairing(job);
    return this.publicPairingJob(job);
  }

  publicPairingJob(job) {
    if (!job) return null;
    return {
      deviceId: job.deviceId,
      deviceName: job.deviceName,
      host: job.host,
      tcpPort: job.tcpPort,
      startedAt: job.startedAt,
    };
  }

  async performPairing(job) {
    let client = null;
    try {
      client = this.createClient();
      job.client = client;
      this.pendingClient = client;
      const result = await client.open({
        host: job.host,
        port: job.tcpPort,
        mode: 'pair',
        token: job.token,
        timeoutMs: this.pairTimeoutMs,
      });
      this.pendingClient = null;
      if (this.closed) {
        client.close('bridge_closed');
        return;
      }
      if (this.pairingInProgress !== job) {
        client.close('pairing_changed');
        return;
      }
      if (result.deviceId !== undefined && result.deviceId !== job.deviceId) {
        throw new DeviceLinkError('identity_mismatch', 'the device identified itself differently than its discovery announcement');
      }
      const name = result.deviceName === undefined ? job.deviceName : cleanDeviceName(result.deviceName);
      if (!name) throw new DeviceLinkError('invalid_device_name', 'the device returned an invalid name');
      this.pairing.recordDevice({
        id: job.deviceId,
        name,
        token: job.token,
        host: job.host,
        port: job.tcpPort,
      });
      this.pairingGeneration += 1;
      this.pairingInProgress = null;
      this.needsRepair = false;
      this.connectionError = null;
      this.lastPairError = null;
      this.log.info?.(`device paired: ${name}`);
      this.attachClient(client, {
        deviceId: job.deviceId,
        deviceName: name,
        host: job.host,
        tcpPort: job.tcpPort,
      });
      client = null;
    } catch (error) {
      this.pendingClient = null;
      if (client) {
        try { client.close('pair_failed'); } catch { /* ignore */ }
      }
      if (this.closed) return;
      if (this.pairingInProgress !== job) return;
      this.pairingInProgress = null;
      this.connectionStatus = this.pairing.device ? 'searching' : 'unpaired';
      this.lastPairError = safeErrorMessage(error);
      this.connectionError = null;
      this.log.warn?.(`device pairing failed: ${this.lastPairError}`);
    }
  }

  attachClient(client, target) {
    if (this.currentClient && this.currentClient !== client) {
      try { this.currentClient.close('superseded'); } catch { /* ignore */ }
    }
    this.currentClient = client;
    this.connectionStatus = 'connected';
    this.connectionError = null;
    this.lastPairError = null;
    this.needsRepair = false;
    this.outSeq = 0;
    this.log.info?.(`device connected: ${target.deviceName} (${target.host}:${target.tcpPort})`);
    if (!this.sendWelcome()) {
      try { client.close('welcome_failed'); } catch { /* ignore */ }
      return;
    }
    this.sendCurrentView();
  }

  handleClientClosed(client, reason) {
    if (this.currentClient !== client) return;
    this.currentClient = null;
    if (this.closed) return;
    this.outSeq = 0;
    this.connectionError = null;
    this.connectionStatus = this.pairing.device
      ? (this.needsRepair ? 'needs_repair' : 'searching')
      : 'unpaired';
    this.log.info?.(`device disconnected: ${String(reason)}`);
    void this.broker.delegateAll('device_disconnected');
    this.scheduleReconnect();
  }

  sendWelcome() {
    const client = this.currentClient;
    if (!client || !client.isConnected()) return false;
    return client.send({
      v: PROTOCOL_VERSION,
      type: 'welcome',
      protocol: `dsh-device-bridge/${PROTOCOL_VERSION}`,
      pcName: this.pcName,
      heartbeatSec: this.heartbeatIntervalMs / 1000,
      maxFramePayload: MAX_FRAME_PAYLOAD,
      approvalTakeover: true,
    });
  }

  revokeDevice() {
    if (this.pairingInProgress) {
      throw new BridgeError('pairing_in_progress', 'cannot remove local pairing while a pairing request is in progress');
    }
    this.pairing.revoke();
    this.pairingGeneration += 1;
    this.needsRepair = false;
    this.lastPairError = null;
    this.connectionError = null;
    this.connectionStatus = 'unpaired';
    if (this.pendingClient) {
      try { this.pendingClient.close('pairing_revoked'); } catch { /* ignore */ }
      this.pendingClient = null;
    }
    if (this.currentClient) {
      try { this.currentClient.close('pairing_revoked'); } catch { /* ignore */ }
    }
    this.log.info?.('local pairing record removed; the device must be unpaired on-device if needed');
  }

  // ------------------------------------------------------------------
  // Device view publishing
  // ------------------------------------------------------------------

  sendCurrentView() {
    const client = this.currentClient;
    if (this.closed || !client?.isConnected()) return;
    const view = this.mirror.getView();
    const approval = view.session ? this.broker.activePromptForView() : null;
    const reset = {
      v: PROTOCOL_VERSION,
      type: 'reset',
      seq: this.nextSeq(),
      session: view.session,
      binding: view.binding,
      runState: view.runState,
      approval,
      serverTime: Date.now(),
    };
    if (!client.send(reset)) return;
    if (view.items.length > 0) {
      this.sendOps(view.items.map((item) => ({ op: 'upsert_item', item })));
    }
  }

  nextSeq() {
    this.outSeq += 1;
    return this.outSeq;
  }

  /**
   * Send view operations in frames small enough for the 8192-byte limit.
   * Returns false when there is no live authenticated device.
   */
  sendOps(ops) {
    const client = this.currentClient;
    if (this.closed || !client?.isConnected()) return false;
    if (!Array.isArray(ops) || ops.length === 0) return true;

    const frames = [];
    let batch = [];
    let seq = this.nextSeq();
    const fits = (candidateSeq, candidateOps) => {
      const message = { v: PROTOCOL_VERSION, type: 'update', seq: candidateSeq, ops: candidateOps };
      try {
        return encodeMessage(message).length - 4 <= MAX_FRAME_PAYLOAD;
      } catch {
        return false;
      }
    };

    for (const op of ops) {
      if (batch.length > 0) {
        const candidate = [...batch, op];
        if (fits(seq, candidate)) {
          batch = candidate;
          continue;
        }
        frames.push({ seq, ops: batch });
        seq += 1;
        batch = [];
      }
      if (!fits(seq, [op])) {
        this.log.warn?.('dropping an oversized device view operation');
        continue;
      }
      batch = [op];
    }
    if (batch.length > 0) frames.push({ seq, ops: batch });

    let allSent = true;
    for (const frame of frames) {
      const ok = client.send({
        v: PROTOCOL_VERSION,
        type: 'update',
        seq: frame.seq,
        ops: frame.ops,
      });
      if (ok) this.outSeq = Math.max(this.outSeq, frame.seq);
      else allSent = false;
    }
    return allSent;
  }

  sendPrompt(prompt) {
    if (this.closed || !this.currentClient?.isConnected()) return false;
    return this.sendOps([{ op: 'open_approval', approval: prompt }]);
  }

  sendCloseApproval(id, outcome) {
    if (this.closed) return false;
    return this.sendOps([{ op: 'close_approval', id, outcome }]);
  }

  // ------------------------------------------------------------------
  // UI focus bridge
  // ------------------------------------------------------------------

  /**
   * Authenticated route used by the browser half. The connection service
   * admits only the owner peer before this handler runs. A null sessionId
   * means the DSH main view is showing a global panel or no session.
   */
  async handleFocusRequest(request) {
    if (this.closed) return new Response('bridge is closed', { status: 503 });
    if (!request || request.method !== 'POST') {
      return new Response('method not allowed', { status: 405, headers: { Allow: 'POST' } });
    }
    let text;
    try {
      const bytes = Buffer.from(await request.arrayBuffer());
      if (bytes.length > 2048) return new Response('body too large', { status: 413 });
      text = bytes.toString('utf8');
    } catch {
      return new Response('bad request', { status: 400 });
    }
    let body;
    try {
      body = JSON.parse(text);
    } catch {
      return new Response('invalid json', { status: 400 });
    }
    if (!body || typeof body !== 'object' || Array.isArray(body)) {
      return new Response('invalid body', { status: 400 });
    }
    const { sessionId } = body;
    if (sessionId !== null && typeof sessionId !== 'string') {
      return new Response('sessionId must be a string or null', { status: 400 });
    }
    if (typeof sessionId === 'string'
      && (sessionId.length === 0 || sessionId.length > 512 || /[\u0000-\u001f\u007f]/.test(sessionId))) {
      return new Response('sessionId is invalid', { status: 400 });
    }
    const changed = this.mirror.setFocusedSession(sessionId);
    if (changed) this.log.info?.(sessionId ? 'DSH UI focus changed' : 'DSH UI has no focused session');
    return new Response(null, { status: 204 });
  }

  // ------------------------------------------------------------------
  // Device actions
  // ------------------------------------------------------------------

  handleDeviceApproval(client, message) {
    if (!client || client !== this.currentClient || !client.isConnected?.()) return;
    if (typeof message.id !== 'string' || message.id.length === 0 || message.id.length > 96) {
      client.send({ v: PROTOCOL_VERSION, type: 'error', code: 'invalid_approval', message: 'approval id is missing or invalid' });
      return;
    }
    const result = this.broker.handleDeviceDecision(message.id, message.decision);
    if (!result.ok) {
      client.send({
        v: PROTOCOL_VERSION,
        type: 'error',
        code: result.code,
        message: result.code === 'stale_approval' ? 'this approval is no longer pending' : 'approval decision was rejected',
      });
    }
  }

  handleDeviceStop(client, message) {
    if (!client || client !== this.currentClient || !client.isConnected?.()) return;
    const requestId = typeof message.requestId === 'string'
      ? message.requestId
      : typeof message.requestId === 'number' && Number.isFinite(message.requestId)
        ? String(message.requestId)
        : '';
    const ack = (ok, code) => {
      client.send({
        v: PROTOCOL_VERSION,
        type: 'ack',
        for: 'stop',
        requestId,
        ok,
        ...(code ? { code } : {}),
      });
    };
    if (!requestId || requestId.length > 96) {
      ack(false, 'bad_request');
      return;
    }
    const binding = typeof message.binding === 'string' ? message.binding : '';
    if (!binding || binding !== this.mirror.getCurrentBinding()) {
      ack(false, 'stale_binding');
      return;
    }
    const agent = this.mirror.getCurrentAgent();
    if (!agent || typeof agent.cancel !== 'function') {
      ack(false, 'not_running');
      return;
    }
    if (agent.status !== 'running') {
      ack(false, 'not_running');
      return;
    }
    try {
      // Match the desktop Stop button: cancel the current turn, but keep
      // queued input in the inbox.
      agent.cancel({ kind: 'user' }, { keepInbox: true });
    } catch (error) {
      this.log.warn?.(`agent cancel failed: ${String(error?.message ?? error)}`);
      ack(false, 'cancel_failed');
      return;
    }
    this.broker.cancelForSession(this.mirror.getCurrentId(), 'cancelled');
    ack(true);
  }

  buildApprovalPrompt(request, sessionId) {
    const context = this.mirror.getApprovalContext(sessionId, request.callId, request.toolName);
    if (!context.ok) {
      this.log.info?.(`approval stays on desktop (${context.reason})`);
      return { ok: false };
    }
    const tool = boundedText(oneLine(context.tool ?? request.toolName ?? '未知工具', APPROVAL_TOOL_MAX), APPROVAL_TOOL_MAX);
    if (tool.truncated) return { ok: false };
    const rawText = context.text || `工具 ${tool.text} 请求执行操作`;
    const text = sanitizeText(rawText);
    if (Buffer.byteLength(text, 'utf8') > APPROVAL_TEXT_MAX) return { ok: false };
    const reason = sanitizeText(request.displayReason ?? request.reason ?? '');
    if (Buffer.byteLength(reason, 'utf8') > APPROVAL_REASON_MAX) return { ok: false };
    const cwd = sanitizeText(context.cwd ?? '');
    if (Buffer.byteLength(cwd, 'utf8') > APPROVAL_CWD_MAX) return { ok: false };

    const prompt = {
      id: `ap_${randomBytes(16).toString('hex')}`,
      title: '允许本次操作？',
      tool: tool.text,
      text,
      scope: 'once',
      ...(reason ? { reason } : {}),
      ...(cwd ? { cwd } : {}),
    };
    try {
      encodeMessage({
        v: PROTOCOL_VERSION,
        type: 'update',
        seq: 999999,
        ops: [{ op: 'open_approval', approval: prompt }],
      });
    } catch {
      this.log.info?.('approval stays on desktop (prompt does not fit one device frame)');
      return { ok: false };
    }
    return { ok: true, prompt };
  }

  // ------------------------------------------------------------------
  // Local administration
  // ------------------------------------------------------------------

  discoverable(device) {
    return {
      deviceId: device.deviceId,
      deviceName: device.deviceName,
      host: device.host,
      tcpPort: device.tcpPort,
      paired: device.paired,
      pairingOpen: device.pairingOpen,
      seenAt: device.seenAt,
    };
  }

  adminState() {
    const view = this.mirror.getView();
    const pairing = this.pairing.status();
    const localPaired = pairing.paired;
    const canStartPairing = !localPaired && !this.pairingInProgress;
    const discovered = this.discovered
      .map((device) => ({
        ...this.discoverable(device),
        canPair: Boolean(canStartPairing && !device.paired && device.pairingOpen),
        isLocalDevice: Boolean(localPaired && device.deviceId === pairing.device.id),
      }))
      .sort((left, right) => {
        if (left.canPair !== right.canPair) return left.canPair ? -1 : 1;
        return left.deviceName.localeCompare(right.deviceName);
      });
    return {
      session: view.session,
      runState: view.runState,
      focus: {
        known: this.mirror.focusSessionId !== undefined,
        sessionId: typeof this.mirror.focusSessionId === 'string' ? this.mirror.focusSessionId : null,
      },
      device: {
        paired: localPaired,
        info: pairing.device,
        connected: this.isDeviceConnected(),
        status: this.connectionStatus,
        needsRepair: this.needsRepair,
        error: this.connectionError,
      },
      discovered,
      discovery: {
        lastScanAt: this.lastDiscoveryAt,
        error: this.discoveryError,
      },
      pairingInProgress: this.publicPairingJob(this.pairingInProgress),
      lastPairError: this.lastPairError,
      autoReconnect: this.autoReconnect,
      pcName: this.pcName,
    };
  }
}
