import os from 'node:os';
import path from 'node:path';
import fs from 'node:fs';
import { randomBytes } from 'node:crypto';
import { PairingStore } from './pairing.js';
import { DeviceServer } from './device-server.js';
import { SessionMirror } from './session-mirror.js';
import { ApprovalBroker } from './approval-broker.js';
import { AdminServer } from './admin-server.js';
import { encodeMessage, MAX_FRAME_PAYLOAD, PROTOCOL_VERSION } from './frames.js';
import { boundedText, sanitizeText, oneLine } from './text.js';

const APPROVAL_TEXT_MAX = 2000;
const APPROVAL_REASON_MAX = 800;
const APPROVAL_CWD_MAX = 500;
const APPROVAL_TOOL_MAX = 96;

/**
 * Host-side orchestration for one paired display device.
 *
 * DSH-specific state is reduced to a small view model here. The device link is
 * a separate plain-TCP server in simple LAN mode; it never receives a DSH
 * session, RPC method, token or file path beyond the display fields documented
 * in README.md.
 */
export class DeviceBridge {
  constructor({
    ctx,
    dataDir,
    host = '0.0.0.0',
    port = 47_321,
    adminPort = 47_322,
    serverName = os.hostname(),
    log = console,
    adminToken = randomBytes(24).toString('base64url'),
  }) {
    this.ctx = ctx;
    this.dataDir = dataDir;
    this.log = log;
    this.serverName = serverName;
    this.closed = false;
    this.started = false;
    this.startPromise = null;
    this.serverError = null;
    this.host = host;
    this.port = port;
    this.adminPort = adminPort;
    this.outSeq = 0;
    this.warnedRootFallback = false;

    fs.mkdirSync(dataDir, { recursive: true });
    this.pairing = new PairingStore({
      file: path.join(dataDir, 'pairings.json'),
      log,
    });
    this.mirror = new SessionMirror({
      getTitle: (session) => this.getSessionTitle(session),
      log,
      hooks: {},
    });
    this.server = new DeviceServer({
      host,
      port,
      pairing: this.pairing,
      log,
      serverName,
      hooks: {},
    });
    this.broker = new ApprovalBroker({
      isDeviceReady: () => this.server.isConnected(),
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
    this.server.hooks = {
      onConnected: (info) => this.onDeviceConnected(info),
      onDisconnected: (info) => this.onDeviceDisconnected(info),
      onApproval: (message) => this.handleDeviceApproval(message),
      onStop: (message) => this.handleDeviceStop(message),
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
    if (!this.pairing.device) this.pairing.ensurePairingCode();
    try {
      await this.server.start();
      this.log.info?.(`device TCP endpoint listening on ${this.host}:${this.server.actualPort} (simple mode, unencrypted)`);
    } catch (error) {
      this.serverError = error;
      this.log.warn?.(`device TCP server did not start: ${String(error?.message ?? error)}`);
    }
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
    this.log.info?.(`bridge data directory: ${this.dataDir}`);
  }

  async close() {
    if (this.closed) return;
    this.closed = true;
    // Let an in-flight start settle before tearing down; otherwise a server
    // could finish listen() after stop() and leak a bound port.
    if (this.startPromise) {
      try { await this.startPromise; } catch { /* startup failure already logged */ }
    }
    try {
      await this.broker.close();
    } catch (error) {
      this.log.warn?.(`approval shutdown failed: ${String(error?.message ?? error)}`);
    }
    try {
      await this.server.stop();
    } catch (error) {
      this.log.warn?.(`device server shutdown failed: ${String(error?.message ?? error)}`);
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
  // Device view publishing
  // ------------------------------------------------------------------

  sendCurrentView() {
    if (this.closed || !this.server.isConnected()) return;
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
    if (!this.server.send(reset)) return;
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
    if (this.closed || !this.server.isConnected()) return false;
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
      const ok = this.server.send({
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
    if (this.closed || !this.server.isConnected()) return false;
    return this.sendOps([{ op: 'open_approval', approval: prompt }]);
  }

  sendCloseApproval(id, outcome) {
    if (this.closed) return false;
    return this.sendOps([{ op: 'close_approval', id, outcome }]);
  }

  onDeviceConnected({ device, newPair, replaced }) {
    this.outSeq = 0;
    this.log.info?.(`device ${newPair ? 'paired' : 'authenticated'}: ${device?.name ?? '(unknown)'}${replaced ? ' (replaced an older connection)' : ''}`);
    this.sendCurrentView();
  }

  onDeviceDisconnected({ device }) {
    this.log.info?.(`device disconnected: ${device?.name ?? '(unknown)'}`);
    void this.broker.delegateAll('device_disconnected');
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

  handleDeviceApproval(message) {
    if (!this.server.isConnected()) return;
    if (typeof message.id !== 'string' || message.id.length === 0 || message.id.length > 96) {
      this.server.send({ v: PROTOCOL_VERSION, type: 'error', code: 'invalid_approval', message: 'approval id is missing or invalid' });
      return;
    }
    const result = this.broker.handleDeviceDecision(message.id, message.decision);
    if (!result.ok) {
      this.server.send({
        v: PROTOCOL_VERSION,
        type: 'error',
        code: result.code,
        message: result.code === 'stale_approval' ? 'this approval is no longer pending' : 'approval decision was rejected',
      });
    }
  }

  handleDeviceStop(message) {
    if (!this.server.isConnected()) return;
    const requestId = typeof message.requestId === 'string'
      ? message.requestId
      : typeof message.requestId === 'number' && Number.isFinite(message.requestId)
        ? String(message.requestId)
        : '';
    const ack = (ok, code) => {
      this.server.send({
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

  adminState() {
    const view = this.mirror.getView();
    const pairing = this.pairing.status();
    return {
      session: view.session,
      runState: view.runState,
      focus: {
        known: this.mirror.focusSessionId !== undefined,
        sessionId: typeof this.mirror.focusSessionId === 'string' ? this.mirror.focusSessionId : null,
      },
      device: {
        paired: pairing.paired,
        info: pairing.device,
        connected: this.server.isConnected(),
      },
      pairing: pairing.pairing,
    };
  }

  revokeDevice() {
    this.pairing.revoke();
    this.server.dropActive('admin_revoked');
    try {
      this.pairing.createPairingCode();
    } catch (error) {
      this.log.warn?.(`cannot create a new pairing code after revoke: ${String(error?.message ?? error)}`);
    }
  }
}
