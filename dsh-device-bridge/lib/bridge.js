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
import {
  USER_QUESTION_OPTIONS_FEATURE,
  prepareUserQuestionPrompt,
} from './user-question.js';
import {
  VOICE_INPUT_FEATURE,
  VoiceInputManager,
  VOICE_TEXT_MAX_BYTES,
  isValidPromptId,
} from './voice-input.js';
import {
  promptErrorMessage,
  isWellFormedString,
} from './voice-errors.js';
import {
  DEFAULT_WHISPER_DIR,
  WhisperSidecar,
} from './whisper-sidecar.js';
import {
  DEVICE_TEST_FILLER_STEPS,
  DEVICE_TEST_SESSION_TITLE,
  deviceTestAbortError,
  runDeviceTestSequence,
} from './device-test.js';

const APPROVAL_TEXT_MAX = 2000;
const APPROVAL_REASON_MAX = 800;
const APPROVAL_CWD_MAX = 500;
const APPROVAL_TOOL_MAX = 96;
const PROMPT_SUBMIT_TIMEOUT_MS = 8_000;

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
 * Protocol v5 keeps the device as the TCP listener (the thin display side)
 * while this PC plugin discovers devices over UDP, opens the TCP connection,
 * optionally pairs after the device's on-screen confirmation, and serves the
 * newest DSH turn as bounded transcript pages. The PC plugin never listens on
 * the LAN TCP port.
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
    unpairTimeoutMs = 8_000,
    heartbeatIntervalMs = 15_000,
    heartbeatTimeoutMs = 45_000,
    testDelayScale = 1,
    testFillerSteps = DEVICE_TEST_FILLER_STEPS,
    whisperDir = DEFAULT_WHISPER_DIR,
    voiceService = null,
    voiceInput = null,
    sessionController = null,
    promptTimeoutMs = PROMPT_SUBMIT_TIMEOUT_MS,
  }) {
    this.ctx = ctx;
    this.dataDir = dataDir;
    this.log = log;
    this.pcName = oneLine(pcName, 64) || 'DSH Desktop';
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
    this.unpairTimeoutMs = unpairTimeoutMs;
    this.heartbeatIntervalMs = heartbeatIntervalMs;
    this.heartbeatTimeoutMs = heartbeatTimeoutMs;
    this.outSeq = 0;
    this.warnedRootFallback = false;
    this.testDelayScale = Number.isFinite(testDelayScale) && testDelayScale >= 0 ? testDelayScale : 1;
    this.testFillerSteps = Number.isSafeInteger(testFillerSteps) && testFillerSteps >= 0
      ? testFillerSteps
      : DEVICE_TEST_FILLER_STEPS;
    this.testRun = null;
    this.lastTestError = null;

    this.currentClient = null;
    this.pendingClient = null;
    this.pairingInProgress = null;
    this.unpairInProgress = null;
    this.pairingGeneration = 0;
    this.discovered = [];
    this.lastDiscoveryAt = null;
    this.discoveryError = null;
    this.lastPairError = null;
    this.lastUnpairError = null;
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
      isDeviceReady: () => this.isDeviceConnected() && !this.unpairInProgress,
      isCurrentSession: (sessionId) => this.mirror.isCurrent(sessionId),
      buildPrompt: (request, sessionId) => this.buildApprovalPrompt(request, sessionId),
      sendPrompt: (prompt) => this.sendPrompt(prompt),
      closePrompt: (id, outcome) => this.sendCloseApproval(id, outcome),
      buildQuestionPrompt: (request, sessionId) => this.buildUserQuestionPrompt(request, sessionId),
      sendQuestionPrompt: (prompt) => this.sendQuestionPrompt(prompt),
      closeQuestionPrompt: (id, outcome) => this.sendCloseQuestion(id, outcome),
      log,
    });
    this.mirror.hooks = {
      onBeforeSessionChange: () => {
        void this.broker.delegateAll('session_changed');
      },
      onReset: () => {
        this.sendCurrentView();
      },
      onTurnReset: () => {
        this.sendCurrentView();
      },
      onViewMeta: (meta) => {
        this.sendViewMeta(meta);
      },
      onOps: (ops) => {
        this.sendOps(ops);
      },
    };
    this.whisper = voiceService ?? new WhisperSidecar({ dir: whisperDir, log });
    this.voiceInput = voiceInput ?? new VoiceInputManager({
      transcribe: (wav, options) => this.whisper.transcribe(wav, options),
      sendResult: (client, message) => this.sendVoiceResult(client, message),
      log,
    });
    this.sessionController = sessionController;
    this.promptTimeoutMs = Number.isFinite(promptTimeoutMs) && promptTimeoutMs > 0
      ? promptTimeoutMs
      : PROMPT_SUBMIT_TIMEOUT_MS;
    this.promptStates = new Map();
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
    if (this.testRun) this.finishDeviceTest(this.testRun, 'bridge_closed');
    if (this.startPromise) {
      try { await this.startPromise; } catch { /* startup failure already logged */ }
    }
    this.clearReconnectTimer();
    if (this.pairingInProgress) {
      try { this.pairingInProgress.client?.close('bridge_closed'); } catch { /* ignore */ }
      this.pairingInProgress = null;
    }
    if (this.unpairInProgress) {
      try { this.unpairInProgress.client?.close('bridge_closed'); } catch { /* ignore */ }
      this.unpairInProgress = null;
    }
    try { this.pendingClient?.close('bridge_closed'); } catch { /* ignore */ }
    this.pendingClient = null;
    try { this.currentClient?.close('bridge_closed'); } catch { /* ignore */ }
    this.currentClient = null;
    try { this.discovery.close(); } catch { /* ignore */ }
    try { this.voiceInput?.close(); } catch (error) {
      this.log.warn?.(`voice input shutdown failed: ${String(error?.message ?? error)}`);
    }
    this.clearPromptStates();
    try {
      await this.whisper?.close?.();
    } catch (error) {
      this.log.warn?.(`voice sidecar shutdown failed: ${String(error?.message ?? error)}`);
    }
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

  handleUserQuestion(request, next) {
    if (this.closed) return next();
    return this.broker.handleQuestionRequest(request, next);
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

  clearReconnectTimer() {
    if (this.reconnectTimer) {
      clearTimeout(this.reconnectTimer);
      this.reconnectTimer = null;
    }
  }

  scheduleReconnect(delay = this.reconnectIntervalMs) {
    if (this.closed || !this.autoReconnect || !this.pairing.device
      || this.currentClient || this.pairingInProgress || this.unpairInProgress || this.needsRepair
      || this.reconnectTimer || this.reconnectBusy) return;
    this.reconnectTimer = setTimeout(() => {
      this.reconnectTimer = null;
      void this.reconnectOnce();
    }, Math.max(0, delay));
    this.reconnectTimer.unref?.();
  }

  /**
   * Run one UDP discovery scan and update the local discovered-device list.
   * This helper has no pairing side effects so remote unpair can use it while
   * retaining the local pairing record until the device confirms.
   */
  async scanDevices({ timeoutMs = this.searchTimeoutMs, host } = {}) {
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
      return devices;
    } catch (error) {
      this.discoveryError = safeErrorMessage(error);
      this.log.warn?.(`device discovery failed: ${String(error?.message ?? error)}`);
      return this.discovered;
    }
  }

  async searchDevices({ timeoutMs = this.searchTimeoutMs, host } = {}) {
    const devices = await this.scanDevices({ timeoutMs, host });
    if (this.closed) return devices;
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
    return devices;
  }

  clientOptions(clientRef) {
    return {
      log: this.log,
      pcName: this.pcName,
      authTimeoutMs: this.authTimeoutMs,
      pairTimeoutMs: this.pairTimeoutMs,
      unpairTimeoutMs: this.unpairTimeoutMs,
      heartbeatIntervalMs: this.heartbeatIntervalMs,
      heartbeatTimeoutMs: this.heartbeatTimeoutMs,
      hooks: {
        onApproval: (message) => this.handleDeviceApproval(clientRef(), message),
        onQuestionAnswer: (message) => this.handleDeviceQuestionAnswer(clientRef(), message),
        onStop: (message) => this.handleDeviceStop(clientRef(), message),
        onPageRequest: (message) => this.handleDevicePageRequest(clientRef(), message),
        onVoiceBegin: (message) => this.handleDeviceVoiceBegin(clientRef(), message),
        onVoiceChunk: (message) => this.handleDeviceVoiceChunk(clientRef(), message),
        onVoiceEnd: (message) => this.handleDeviceVoiceEnd(clientRef(), message),
        onPrompt: (message) => {
          void this.handleDevicePrompt(clientRef(), message).catch((error) => {
            this.log.warn?.(`device prompt handler failed: ${String(error?.message ?? error)}`);
          });
        },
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

  createTemporaryClient() {
    return this.clientFactory({
      log: this.log,
      pcName: this.pcName,
      unpairTimeoutMs: this.unpairTimeoutMs,
      hooks: {},
    });
  }

  async reconnectOnce() {
    if (this.closed || this.reconnectBusy || !this.autoReconnect || this.unpairInProgress) return;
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
      if (this.closed || generation !== this.pairingGeneration || !this.pairing.device || this.unpairInProgress) {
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
    if (this.unpairInProgress) throw new BridgeError('unpair_in_progress', 'an unpair request is in progress');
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
    this.lastUnpairError = null;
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
      this.lastUnpairError = null;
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
    this.lastUnpairError = null;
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
    this.voiceInput?.dropClient(client);
    this.dropPromptState(client);
    if (this.currentClient !== client) return;
    this.currentClient = null;
    if (this.closed) return;
    this.outSeq = 0;
    this.connectionError = null;
    this.connectionStatus = this.pairing.device
      ? (this.needsRepair ? 'needs_repair' : 'searching')
      : 'unpaired';
    this.log.info?.(`device disconnected: ${String(reason)}`);
    if (this.testRun) this.finishDeviceTest(this.testRun, 'device_disconnected');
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

  async findUnpairTarget(record, host) {
    const devices = await this.scanDevices({
      timeoutMs: this.searchTimeoutMs,
      host: typeof host === 'string' && host.length > 0 ? host : record.host,
    });
    const found = devices.find((device) => device.deviceId === record.id);
    if (found) {
      this.pairing.updateEndpoint(found.host, found.tcpPort);
      this.pairing.updateDeviceName(found.deviceName);
      return { host: found.host, tcpPort: found.tcpPort };
    }
    // UDP broadcasts may be filtered even while the device's TCP listener is
    // reachable. The saved endpoint is explicitly allowed for the temporary
    // unpair connection.
    return { host: record.host, tcpPort: record.port };
  }

  describeUnpairFailure(error) {
    const code = typeof error?.code === 'string' && error.code ? error.code : 'unpair_failed';
    const messages = {
      auth_failed: '设备拒绝了本机保存的配对 token，未解除配对。',
      invalid_request: '设备返回 invalid_request（解除配对请求无效），未解除配对。',
      internal: '设备内部错误，未解除配对。',
      unsupported_type: '设备固件不支持 unpair 扩展，本机配对未删除；请更新设备固件。',
      unsupported_protocol: '设备协议版本不支持 unpair，本机配对未删除。',
      auth_required: '设备要求先进行 pair/auth；当前设备固件可能不支持临时连接上的 unpair，请更新设备固件。',
      unpair_timeout: '等待设备确认解除配对超时；请确认设备已进入 DSH 监控模式并保持屏幕点亮未锁屏。',
      connect_failed: '无法连接设备；请确认设备已连接 Wi-Fi、处于 DSH 监控模式并保持屏幕点亮未锁屏。',
      connect_timeout: '连接设备超时；请确认设备已连接 Wi-Fi、处于 DSH 监控模式并保持屏幕点亮未锁屏。',
      connection_closed: '设备在返回解除配对结果前关闭了连接，本机配对未删除。',
      device_not_found: '未发现已配对设备；请先让设备进入 DSH 监控模式并保持亮屏，必要时先用“按 IP 搜索”。',
      unexpected_message: '设备返回了不符合预期的响应，可能是不支持 unpair 的旧固件；本机配对未删除。',
      send_failed: '电脑无法发送解除配对请求。',
      not_connected: '当前没有可用的设备连接。',
      protocol_error: '设备返回的帧无法解析，本机配对未删除。',
      invalid_frame_length: '设备返回了非法帧长度，本机配对未删除。',
      invalid_json: '设备返回了无效 JSON，本机配对未删除。',
      invalid_message: '设备返回了无效消息，本机配对未删除。',
      not_paired: '本机没有已配对设备。',
      pairing_in_progress: '正在配对，不能同时解除配对。',
      unpair_in_progress: '解除配对请求已经在进行中。',
      closed: '插件正在关闭。',
    };
    const message = messages[code]
      ?? `远程解除配对失败（${code}）${error?.message ? `：${safeErrorMessage(error)}` : ''}`;
    return { code, message };
  }

  finishRemoteUnpair(deviceId) {
    this.pairing.revoke();
    this.pairingGeneration += 1;
    this.needsRepair = false;
    this.lastPairError = null;
    this.lastUnpairError = null;
    this.connectionError = null;
    this.connectionStatus = 'unpaired';
    this.outSeq = 0;
    this.clearReconnectTimer();
    const current = this.currentClient;
    this.currentClient = null;
    if (current) {
      try { current.close('unpaired'); } catch { /* ignore */ }
    }
    if (this.pendingClient) {
      try { this.pendingClient.close('unpaired'); } catch { /* ignore */ }
      this.pendingClient = null;
    }
    if (deviceId) this.discovered = this.discovered.filter((device) => device.deviceId !== deviceId);
    if (this.testRun) this.finishDeviceTest(this.testRun, 'device_unpaired');
    if (!this.closed) void this.broker.delegateAll('device_unpaired');
  }

  /**
   * Send unpair to the device, either on the active authenticated connection
   * or on a fresh connection that sends unpair without pair/auth first. The
   * local pairing record is removed only after a successful unpair_result.
   */
  async unpairDevice({ timeoutMs = this.unpairTimeoutMs, host } = {}) {
    if (this.closed) throw new BridgeError('closed', 'bridge is closed');
    if (this.unpairInProgress) throw new BridgeError('unpair_in_progress', 'an unpair request is already in progress');
    if (this.pairingInProgress) throw new BridgeError('pairing_in_progress', 'cannot unpair while a pairing request is in progress');
    const record = this.pairing.publicDevice();
    const token = this.pairing.getToken();
    if (!record || !token) throw new BridgeError('not_paired', 'this PC has no paired device');

    const job = { startedAt: Date.now(), client: null };
    this.unpairInProgress = job;
    this.lastUnpairError = null;
    this.pairingGeneration += 1;
    this.clearReconnectTimer();
    const active = this.currentClient?.isConnected?.() ? this.currentClient : null;
    if (!active && this.pendingClient) {
      try { this.pendingClient.close('unpair_started'); } catch { /* ignore */ }
      this.pendingClient = null;
    }

    try {
      if (active) {
        await active.requestUnpair({ token, timeoutMs });
      } else {
        const target = await this.findUnpairTarget(record, host);
        const client = this.createTemporaryClient();
        job.client = client;
        try {
          await client.open({
            host: target.host,
            port: target.tcpPort,
            mode: 'unpair',
            token,
            timeoutMs,
          });
        } finally {
          try { client.close('unpair_complete'); } catch { /* ignore */ }
          if (job.client === client) job.client = null;
        }
      }
      this.finishRemoteUnpair(record.id);
      this.log.info?.('remote unpair succeeded; local pairing removed');
      return { ok: true };
    } catch (error) {
      const failure = this.describeUnpairFailure(error);
      this.lastUnpairError = failure.message;
      this.log.warn?.(`remote unpair failed (${failure.code}): ${failure.message}`);
      throw new BridgeError(failure.code, failure.message);
    } finally {
      if (job.client) {
        try { job.client.close('unpair_complete'); } catch { /* ignore */ }
        job.client = null;
      }
      if (this.unpairInProgress === job) this.unpairInProgress = null;
      if (!this.closed && this.pairing.device) this.scheduleReconnect();
    }
  }

  revokeDevice() {
    if (this.pairingInProgress) {
      throw new BridgeError('pairing_in_progress', 'cannot remove local pairing while a pairing request is in progress');
    }
    if (this.unpairInProgress) {
      throw new BridgeError('unpair_in_progress', 'cannot remove local pairing while an unpair request is in progress');
    }
    this.pairing.revoke();
    this.pairingGeneration += 1;
    this.needsRepair = false;
    this.lastPairError = null;
    this.lastUnpairError = null;
    this.connectionError = null;
    this.connectionStatus = 'unpaired';
    this.clearReconnectTimer();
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
    const question = view.session
      && this.currentClient?.supports?.(USER_QUESTION_OPTIONS_FEATURE) === true
      ? this.broker.activeQuestionForView()
      : null;
    const reset = {
      v: PROTOCOL_VERSION,
      type: 'reset',
      seq: this.nextSeq(),
      session: view.session,
      binding: view.binding,
      runState: view.runState,
      turn: view.turn,
      pageCount: view.pageCount,
      latestPage: view.latestPage,
      approval,
      question,
      serverTime: Date.now(),
    };
    client.send(reset);
  }

  /**
   * Notify the device that page structure changed. Page contents are pulled via
   * page_request, so this small message never repeats a full page. Step state
   * changes continue to travel as compact update ops.
   */
  sendViewMeta(meta) {
    const client = this.currentClient;
    if (this.closed || !client?.isConnected()) return false;
    if (!meta || !Number.isSafeInteger(meta.turn) || typeof meta.binding !== 'string') return false;
    if (!Number.isSafeInteger(meta.pageCount) || meta.pageCount < 0) return false;
    const changedPages = Array.isArray(meta.changedPages)
      ? meta.changedPages.filter((page) => Number.isSafeInteger(page) && page >= 0 && page < meta.pageCount)
      : [];
    return client.send({
      v: PROTOCOL_VERSION,
      type: 'view_meta',
      binding: meta.binding,
      turn: meta.turn,
      pageCount: meta.pageCount,
      latestPage: meta.pageCount > 0 ? meta.pageCount - 1 : null,
      changedPages,
    });
  }

  handleDevicePageRequest(client, message) {
    if (!client || client !== this.currentClient || !client.isConnected?.()) return;
    const binding = typeof message.binding === 'string' ? message.binding : null;
    const turn = Number.isSafeInteger(message.turn) ? message.turn : null;
    const page = Number.isSafeInteger(message.page) && message.page >= 0 ? message.page : null;
    const view = this.mirror.getView();
    if (!binding || turn === null || page === null) {
      this.sendPageError(client, {
        binding: view.binding,
        turn: view.turn,
        page: Number.isSafeInteger(message.page) ? message.page : null,
        code: 'invalid_request',
      });
      return;
    }
    const result = this.mirror.getCurrentPage({ binding, turn, page });
    if (!result.ok) {
      this.sendPageError(client, {
        binding: result.binding ?? view.binding,
        turn: result.turn ?? view.turn,
        page,
        code: result.code,
      });
      return;
    }
    const sent = this.sendPage(client, page, result);
    if (!sent) {
      this.sendPageError(client, {
        binding: result.binding,
        turn: result.turn,
        page,
        code: 'send_failed',
      });
    }
  }

  sendPageError(client, { binding, turn, page, code }) {
    return client.send({
      v: PROTOCOL_VERSION,
      type: 'page_error',
      binding: binding ?? null,
      turn: turn ?? null,
      page: page ?? null,
      code,
    });
  }

  /**
   * Send one page as begin/items/end frames. Pages can exceed the 8192-byte
   * frame limit, so items are batched and the device assembles the page before
   * atomically replacing its cached copy.
   */
  sendPage(client, page, result) {
    const common = {
      v: PROTOCOL_VERSION,
      binding: result.binding,
      turn: result.turn,
      page,
    };
    if (!client.send({
      v: PROTOCOL_VERSION,
      type: 'page_begin',
      binding: result.binding,
      turn: result.turn,
      page,
      pageCount: result.pageCount,
      latestPage: result.latestPage,
    })) return false;

    const itemBase = { ...common, type: 'page_items' };
    const fits = (items) => {
      try {
        return encodeMessage({ ...itemBase, items }).length - 4 <= MAX_FRAME_PAYLOAD;
      } catch {
        return false;
      }
    };
    let batch = [];
    for (const item of result.items) {
      if (fits([...batch, item])) {
        batch.push(item);
        continue;
      }
      if (batch.length > 0) {
        if (!client.send({ ...itemBase, items: batch })) return false;
        batch = [];
      }
      if (!fits([item])) {
        this.log.warn?.('cannot send oversized transcript page item');
        return false;
      }
      batch = [item];
    }
    if (batch.length > 0 && !client.send({ ...itemBase, items: batch })) return false;
    return client.send({
      v: PROTOCOL_VERSION,
      type: 'page_end',
      binding: result.binding,
      turn: result.turn,
      page,
    });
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

  sendQuestionPrompt(prompt) {
    const client = this.currentClient;
    if (this.closed || !client?.isConnected()) return false;
    // Re-check at activation time: a replacement connection from a device that
    // does not advertise option prompts must delegate rather than receive an
    // unanswerable modal.
    if (client.supports?.(USER_QUESTION_OPTIONS_FEATURE) !== true) return false;
    return this.sendOps([{ op: 'open_question', question: prompt }]);
  }

  sendCloseQuestion(id, outcome) {
    if (this.closed) return false;
    return this.sendOps([{ op: 'close_question', id, outcome }]);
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
    if (this.testRun) {
      // The test owns the device view. Keep the latest real UI focus for the
      // moment the test ends instead of switching the mirror mid-test.
      this.testRun.deferredFocus = sessionId;
      return new Response(null, { status: 204 });
    }
    const changed = this.mirror.setFocusedSession(sessionId);
    if (changed) this.log.info?.(sessionId ? 'DSH UI focus changed' : 'DSH UI has no focused session');
    return new Response(null, { status: 204 });
  }

  // ------------------------------------------------------------------
  // Device test turn
  // ------------------------------------------------------------------

  deviceTestStatus() {
    const run = this.testRun;
    const pendingPrompt = this.broker.hasPending();
    return {
      active: Boolean(run),
      phase: run?.phase ?? null,
      completed: Boolean(run?.completed),
      canStart: this.canStartDeviceTest(),
      canStop: Boolean(run),
      pendingPrompt,
      questionSupported: run ? run.questionSupported : null,
      startedAt: run?.startedAt ?? null,
    };
  }

  canStartDeviceTest() {
    return !this.closed
      && !this.testRun
      && this.isDeviceConnected()
      && !this.unpairInProgress
      && !this.pairingInProgress
      && !this.broker.hasPending();
  }

  /**
   * Start a synthetic DSH turn on the device. It temporarily becomes the
   * current mirrored session, runs entirely from an in-memory event script and
   * uses the normal page/approval/question paths; no DSH model or user session
   * is involved. The view is kept after the final answer until stopDeviceTest()
   * or a device disconnect.
   */
  startDeviceTest() {
    if (this.closed) throw new BridgeError('closed', '插件正在关闭');
    if (this.testRun) throw new BridgeError('test_in_progress', '设备测试正在进行中');
    if (!this.isDeviceConnected() || this.unpairInProgress || this.pairingInProgress) {
      throw new BridgeError('not_connected', '设备未连接');
    }
    if (this.broker.hasPending()) {
      throw new BridgeError('prompts_pending', '当前有等待中的审批或选项问答，请稍后再测试');
    }

    this.lastTestError = null;
    const id = `device-test-${randomBytes(12).toString('hex')}`;
    const controller = new AbortController();
    let run = null;
    const agent = {
      id,
      status: 'running',
      session: {
        id,
        seq: 0,
        title: DEVICE_TEST_SESSION_TITLE,
        header: { cwd: '/device-test' },
      },
      cancel: () => {
        if (run && this.testRun === run) {
          controller.abort(deviceTestAbortError('device test stopped by device'));
        }
      },
    };
    run = {
      id,
      agent,
      session: agent.session,
      controller,
      phase: 'starting',
      seq: 0,
      startedAt: Date.now(),
      previousFocus: this.mirror.focusSessionId,
      deferredFocus: undefined,
      questionSupported: this.currentClient?.supports?.(USER_QUESTION_OPTIONS_FEATURE) === true,
      cleaned: false,
      completed: false,
    };
    this.testRun = run;
    try {
      this.mirror.addAgent(agent, { select: false });
      this.mirror.focusSessionId = id;
      this.mirror.applyFocusedSelection();
    } catch (error) {
      this.finishDeviceTest(run, 'start_failed');
      throw error instanceof BridgeError
        ? error
        : new BridgeError('test_start_failed', String(error?.message ?? error));
    }
    this.log.info?.('device test turn started');
    void this.runDeviceTest(run);
    return this.adminState();
  }

  stopDeviceTest() {
    if (!this.testRun) return this.adminState();
    this.finishDeviceTest(this.testRun, 'console_stop');
    return this.adminState();
  }

  async runDeviceTest(run) {
    const activity = {
      emit: (type, data) => {
        if (this.testRun !== run || run.controller.signal.aborted) throw deviceTestAbortError();
        run.seq += 1;
        run.session.seq = run.seq;
        this.mirror.handleSessionEvent(run.session, {
          type,
          seq: run.seq,
          time: Date.now(),
          data,
        });
      },
      requestApproval: (spec) => {
        if (this.testRun !== run || run.controller.signal.aborted) {
          return Promise.reject(deviceTestAbortError());
        }
        return this.handleApproval({
          agent: run.agent,
          toolName: spec.toolName,
          callId: spec.callId,
          reason: spec.reason,
          signal: run.controller.signal,
        }, () => Promise.resolve('rejected'));
      },
      requestQuestion: (spec) => {
        if (this.testRun !== run || run.controller.signal.aborted) {
          return Promise.reject(deviceTestAbortError());
        }
        const questions = Array.isArray(spec.questions) ? spec.questions : [];
        const fallback = {
          answers: questions.map((question) => ({
            id: question.id,
            selected: question.multiSelect === true
              ? []
              : [question.options?.[0]?.label].filter((label) => typeof label === 'string'),
          })),
        };
        return this.handleUserQuestion({
          agent: run.agent,
          wait: { callId: spec.waitCallId },
          signal: run.controller.signal,
          questions,
        }, () => Promise.resolve(fallback));
      },
      setPhase: (phase) => {
        if (this.testRun === run) run.phase = phase;
      },
      signal: run.controller.signal,
      delayScale: this.testDelayScale,
      fillerSteps: this.testFillerSteps,
      questionSupported: run.questionSupported,
    };

    try {
      await runDeviceTestSequence(activity);
      if (this.testRun !== run) return;
      if (run.controller.signal.aborted) {
        this.finishDeviceTest(run, 'aborted');
        return;
      }
      run.agent.status = 'idle';
      this.mirror.handleAgentStatus(run.agent, 'idle');
      if (this.testRun !== run) return;
      run.phase = 'completed';
      run.completed = true;
      this.log.info?.('device test turn completed; test view is kept until stopped');
    } catch (error) {
      if (this.testRun !== run) return;
      if (run.controller.signal.aborted) {
        this.finishDeviceTest(run, 'stopped');
        return;
      }
      this.lastTestError = safeErrorMessage(error, 400);
      this.log.warn?.(`device test failed: ${this.lastTestError}`);
      this.finishDeviceTest(run, 'error');
    }
  }

  finishDeviceTest(run, reason = 'stopped') {
    if (!run || run.cleaned) return;
    run.cleaned = true;
    if (this.testRun === run) this.testRun = null;
    if (!run.controller.signal.aborted) {
      try { run.controller.abort(deviceTestAbortError(`device test stopped (${reason})`)); } catch { /* ignore */ }
    }
    try {
      this.broker.cancelForSession(run.id, 'cancelled');
    } catch (error) {
      this.log.warn?.(`cannot cancel device test prompts: ${String(error?.message ?? error)}`);
    }
    this.restoreMirrorAfterDeviceTest(run);
    this.log.info?.(`device test stopped (${String(reason)})`);
  }

  restoreMirrorAfterDeviceTest(run) {
    const focus = run.deferredFocus !== undefined ? run.deferredFocus : run.previousFocus;
    if (focus === undefined) {
      this.mirror.focusSessionId = undefined;
      this.mirror.removeSession(run.id);
      return;
    }
    this.mirror.focusSessionId = focus;
    this.mirror.applyFocusedSelection();
    this.mirror.removeSession(run.id);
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

  handleDeviceQuestionAnswer(client, message) {
    if (!client || client !== this.currentClient || !client.isConnected?.()) return;
    if (typeof message.id !== 'string' || message.id.length === 0 || message.id.length > 96) {
      client.send({ v: PROTOCOL_VERSION, type: 'error', code: 'invalid_question', message: 'question id is missing or invalid' });
      return;
    }
    const result = this.broker.handleDeviceQuestionAnswer(message.id, message.answers);
    if (result.ok) return;
    let description;
    if (result.code === 'stale_question') description = 'this question is no longer pending';
    else description = `question answer was rejected${result.reason ? ` (${result.reason})` : ''}`;
    client.send({
      v: PROTOCOL_VERSION,
      type: 'error',
      code: result.code,
      message: description,
    });
  }

  // ------------------------------------------------------------------
  // Device voice input and prompt submission (voice-input extension)
  // ------------------------------------------------------------------

  setSessionController(service) {
    this.sessionController = service ?? null;
  }

  resolveSessionController() {
    const service = this.sessionController;
    if (service && typeof service.prompt === 'function') return service;
    try {
      const candidate = this.ctx?.get?.('sessionController');
      if (candidate && typeof candidate.prompt === 'function') return candidate;
    } catch {
      // The service may not be visible from this context scope.
    }
    return null;
  }

  isCurrentDeviceClient(client) {
    return Boolean(!this.closed && client && client === this.currentClient && client.isConnected?.());
  }

  isCurrentVoiceClient(client) {
    return this.isCurrentDeviceClient(client)
      && client.supports?.(VOICE_INPUT_FEATURE) === true;
  }

  sendVoiceResult(client, message) {
    if (!this.isCurrentVoiceClient(client)) return false;
    try {
      return client.send(message) === true;
    } catch (error) {
      this.log.warn?.(`voice result send failed: ${String(error?.message ?? error)}`);
      return false;
    }
  }

  handleDeviceVoiceBegin(client, message) {
    if (!this.isCurrentVoiceClient(client)) return;
    this.voiceInput?.begin(client, message);
  }

  handleDeviceVoiceChunk(client, message) {
    if (!this.isCurrentVoiceClient(client)) return;
    this.voiceInput?.chunk(client, message);
  }

  handleDeviceVoiceEnd(client, message) {
    if (!this.isCurrentVoiceClient(client)) return;
    this.voiceInput?.end(client, message);
  }

  promptStateFor(client) {
    let state = this.promptStates.get(client);
    if (!state) {
      state = { results: new Map(), inFlight: new Map() };
      this.promptStates.set(client, state);
    }
    return state;
  }

  dropPromptState(client) {
    const state = this.promptStates.get(client);
    if (!state) return;
    this.promptStates.delete(client);
    for (const entry of state.inFlight.values()) {
      entry.canceled = true;
      try { entry.controller?.abort(); } catch { /* ignore */ }
    }
    state.inFlight.clear();
    state.results.clear();
  }

  clearPromptStates() {
    for (const client of [...this.promptStates.keys()]) this.dropPromptState(client);
  }

  promptResultMessage(id, outcome) {
    if (outcome.ok) {
      return { v: PROTOCOL_VERSION, type: 'prompt_result', id, ok: true };
    }
    return {
      v: PROTOCOL_VERSION,
      type: 'prompt_result',
      id,
      ok: false,
      code: outcome.code,
      message: promptErrorMessage(outcome.code),
    };
  }

  sendPromptOutcome(client, id, outcome) {
    if (!this.isCurrentDeviceClient(client)) return false;
    try {
      return client.send(this.promptResultMessage(id, outcome)) === true;
    } catch (error) {
      this.log.warn?.(`prompt result send failed: ${String(error?.message ?? error)}`);
      return false;
    }
  }

  cachePromptOutcome(state, id, outcome) {
    // Kept for the lifetime of the connection so a duplicate id can never
    // resubmit work; the whole cache is discarded when the client closes.
    state.results.set(id, outcome);
  }

  finishPrompt(client, state, id, outcome) {
    this.cachePromptOutcome(state, id, outcome);
    this.sendPromptOutcome(client, id, outcome);
  }

  promptErrorCode(error) {
    const code = typeof error?.code === 'string' ? error.code : '';
    if (code === 'session/agent-busy' || code === 'gateway/agent-busy') return 'agent_busy';
    if (code === 'session/not-found' || code === 'session/not-attached') return 'no_session';
    if (code === 'gateway/bad-request' || code === 'session/attachment-invalid') return 'invalid_text';
    return 'submit_failed';
  }

  /**
   * Forward one device prompt to the currently focused idle root agent through
   * DSH's Host session controller. The controller's `prompt` method is the
   * same admission path used by the desktop input box; `mode: "queue"` is a
   * normal next-turn user message (not a system instruction, shell command or
   * session switch). The call resolves after admission, not after the turn.
   */
  async handleDevicePrompt(client, message) {
    if (!this.isCurrentDeviceClient(client)) return;
    const rawId = message?.id;
    const id = typeof rawId === 'string' ? rawId : null;
    if (client.supports?.(VOICE_INPUT_FEATURE) !== true) {
      if (id && id.length <= 64) {
        this.sendPromptOutcome(client, id, { ok: false, code: 'unsupported' });
      }
      return;
    }
    if (!isValidPromptId(id)) {
      if (id && id.length <= 64) {
        this.sendPromptOutcome(client, id, { ok: false, code: 'unsupported' });
      }
      return;
    }

    const state = this.promptStateFor(client);
    const prior = state.results.get(id);
    if (prior) {
      this.sendPromptOutcome(client, id, prior);
      return;
    }
    if (state.inFlight.has(id)) return;
    if (state.inFlight.size > 0) {
      this.finishPrompt(client, state, id, { ok: false, code: 'agent_busy' });
      return;
    }

    const text = message?.text;
    if (typeof text !== 'string' || !isWellFormedString(text) || text.trim().length === 0
      || Buffer.byteLength(text, 'utf8') > VOICE_TEXT_MAX_BYTES) {
      this.finishPrompt(client, state, id, { ok: false, code: 'invalid_text' });
      return;
    }
    if (this.testRun) {
      this.finishPrompt(client, state, id, { ok: false, code: 'test_running' });
      return;
    }

    const agent = this.mirror.getCurrentAgent();
    const sessionId = this.mirror.getCurrentId();
    const binding = this.mirror.getCurrentBinding();
    if (!agent || !sessionId || !binding || typeof agent.followup !== 'function') {
      this.finishPrompt(client, state, id, { ok: false, code: 'no_session' });
      return;
    }
    if (agent.status === 'running') {
      this.finishPrompt(client, state, id, { ok: false, code: 'agent_busy' });
      return;
    }
    if (this.broker.hasPending()) {
      this.finishPrompt(client, state, id, { ok: false, code: 'approval_pending' });
      return;
    }

    const controller = this.resolveSessionController();
    if (!controller) {
      this.log.warn?.('sessionController.prompt is unavailable; device prompt rejected');
      this.finishPrompt(client, state, id, { ok: false, code: 'submit_failed' });
      return;
    }

    const request = {
      requestId: `device-${randomBytes(12).toString('hex')}`,
      sessionId,
      mode: 'queue',
      content: [{ type: 'text', text }],
    };
    const abort = new AbortController();
    const inFlight = { controller: abort, canceled: false };
    state.inFlight.set(id, inFlight);
    let timer = null;
    let outcome;
    try {
      const aborted = new Promise((_, reject) => {
        abort.signal.addEventListener('abort', () => {
          const error = new Error('prompt submission cancelled');
          error.name = 'AbortError';
          reject(error);
        }, { once: true });
      });
      timer = setTimeout(() => abort.abort(), this.promptTimeoutMs);
      const accepted = await Promise.race([
        Promise.resolve().then(() => controller.prompt(request, abort.signal)),
        aborted,
      ]);
      if (accepted?.accepted !== true) throw new Error('prompt was not accepted');
      outcome = { ok: true };
    } catch (error) {
      outcome = { ok: false, code: this.promptErrorCode(error) };
    } finally {
      if (timer !== null) clearTimeout(timer);
    }

    if (this.promptStates.get(client) !== state) return;
    state.inFlight.delete(id);
    if (inFlight.canceled) return;
    this.finishPrompt(client, state, id, outcome);
    if (outcome.ok) {
      this.log.info?.(`device prompt accepted id=${id} session=${sessionId} bytes=${Buffer.byteLength(text, 'utf8')}`);
    } else {
      this.log.warn?.(`device prompt rejected id=${id} code=${outcome.code}`);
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

  /**
   * Build one device prompt for an ordinary blocking `ask_user_question` batch.
   * Only option-based questions with no DSH special intent are taken over. The
   * device must first advertise the optional feature; otherwise the request
   * stays on the normal desktop chain. The generated id is stable for this
   * pending request, including across device reconnects.
   */
  buildUserQuestionPrompt(request, sessionId) {
    const client = this.currentClient;
    if (!client?.isConnected?.() || client.supports?.(USER_QUESTION_OPTIONS_FEATURE) !== true) {
      this.log.info?.('user question stays on desktop (device does not advertise option-prompt support)');
      return { ok: false };
    }
    if (request?.wait?.timed === true) {
      this.log.info?.('user question stays on desktop (timed question)');
      return { ok: false };
    }
    const id = `uq_${randomBytes(16).toString('hex')}`;
    const prepared = prepareUserQuestionPrompt(request?.questions, { id });
    if (!prepared.ok) {
      this.log.info?.(`user question stays on desktop (${prepared.reason})`);
      return { ok: false };
    }
    const prompt = prepared.prompt;

    // The prompt is sent inside one update op and repeated in reset after a
    // reconnect, so both frames must fit the protocol payload bound.
    const update = {
      v: PROTOCOL_VERSION,
      type: 'update',
      seq: 999999,
      ops: [{ op: 'open_question', question: prompt }],
    };
    const view = this.mirror.getView();
    const reset = {
      v: PROTOCOL_VERSION,
      type: 'reset',
      seq: 999999,
      session: view.session,
      binding: view.binding,
      runState: view.runState,
      turn: view.turn,
      pageCount: view.pageCount,
      latestPage: view.latestPage,
      approval: null,
      question: prompt,
      serverTime: Date.now(),
    };
    try {
      if (encodeMessage(update).length - 4 > MAX_FRAME_PAYLOAD
        || encodeMessage(reset).length - 4 > MAX_FRAME_PAYLOAD) {
        this.log.info?.('user question stays on desktop (prompt does not fit one device frame)');
        return { ok: false };
      }
    } catch {
      this.log.info?.('user question stays on desktop (prompt could not be encoded)');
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
      unpairInProgress: Boolean(this.unpairInProgress),
      test: this.deviceTestStatus(),
      lastTestError: this.lastTestError,
      lastPairError: this.lastPairError,
      lastUnpairError: this.lastUnpairError,
      autoReconnect: this.autoReconnect,
      pcName: this.pcName,
    };
  }
}
