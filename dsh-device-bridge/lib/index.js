import os from 'node:os';
import path from 'node:path';
import { DeviceBridge } from './bridge.js';
import { CONSOLE_ROUTES, handleConsoleRequest } from './console-api.js';
import { DEFAULT_WHISPER_DIR } from './whisper-sidecar.js';

const PREFIX = '[dsh-device-bridge]';

function createLog() {
  return {
    info: (...args) => console.log(PREFIX, ...args),
    warn: (...args) => console.warn(PREFIX, ...args),
    error: (...args) => console.error(PREFIX, ...args),
  };
}

function readPort(log, name, fallback, { allowZero = true } = {}) {
  const raw = process.env[name];
  if (raw === undefined || raw === '') return fallback;
  const value = Number(raw);
  if (!Number.isInteger(value) || value < (allowZero ? 0 : 1) || value > 65535) {
    log.warn?.(`${name}="${raw}" is not a valid port; using ${fallback}`);
    return fallback;
  }
  return value;
}

function resolveDataDir(log) {
  const home = process.env.DSH_HOME || path.join(os.homedir(), '.dsh');
  const configured = process.env.DSH_DEVICE_BRIDGE_DATA_DIR;
  if (!configured) return path.join(home, 'device-bridge');
  try {
    return path.isAbsolute(configured) ? path.normalize(configured) : path.resolve(home, configured);
  } catch (error) {
    log.warn?.(`invalid DSH_DEVICE_BRIDGE_DATA_DIR: ${String(error?.message ?? error)}`);
    return path.join(home, 'device-bridge');
  }
}

/**
 * DSH Host plugin entry.
 *
 * The plugin registers its approval and user-question listeners immediately,
 * with `prepend`, so that they run before DSH's browser forwarders. It only
 * takes over a request while a device is authenticated, the request belongs to
 * the mirrored root session, and (for questions) the device advertises the
 * option-prompt feature; otherwise it returns `next()` unchanged.
 *
 * Protocol v5: this PC is the TCP client. It discovers devices on UDP, opens
 * the device's TCP listener, asks the device to confirm a new pairing, and
 * reconnects automatically with the saved token. The current turn is exposed as
 * bounded pages; the device pulls pages with page_request.
 */
export function apply(ctx) {
  const log = createLog();
  const discoveryPort = readPort(log, 'DSH_DEVICE_BRIDGE_DISCOVERY_PORT', 47_320, { allowZero: false });
  const adminPort = readPort(log, 'DSH_DEVICE_BRIDGE_ADMIN_PORT', 47_322);
  const dataDir = resolveDataDir(log);
  const pcName = process.env.DSH_DEVICE_BRIDGE_PC_NAME?.trim() || os.hostname();
  const whisperDir = process.env.DSH_DEVICE_BRIDGE_WHISPER_DIR?.trim() || DEFAULT_WHISPER_DIR;

  let bridge;
  try {
    bridge = new DeviceBridge({
      ctx,
      dataDir,
      discoveryPort,
      adminPort,
      pcName,
      whisperDir,
      log,
    });
  } catch (error) {
    log.error(`failed to initialize: ${String(error?.stack ?? error)}`);
    return;
  }

  const register = (name, listener, options) => {
    try {
      ctx.on(name, listener, { global: true, ...options });
    } catch (error) {
      log.error(`cannot register ${name}: ${String(error?.message ?? error)}`);
    }
  };

  // Prepend is load-bearing: these listeners must wrap DSH's browser
  // forwarders so that a device-owned request never opens the desktop popup.
  register('approval/request', (request, next) => bridge.handleApproval(request, next), { prepend: true });
  register('user-questions/request', (request, next) => bridge.handleUserQuestion(request, next), { prepend: true });
  register('agent/created', (payload) => bridge.observeAgentCreated(payload));
  register('agent/status', (payload) => bridge.observeAgentStatus(payload));
  register('agent/error', (payload) => bridge.observeAgentError(payload));
  register('agent/disposed', (payload) => bridge.observeAgentDisposed(payload));
  register('session/event', (session, event) => bridge.observeSessionEvent(session, event));
  register('session/disposed', (session) => bridge.observeSessionDisposed(session));

  const seed = (agents) => {
    try {
      const roots = agents?.roots?.() ?? [];
      if (Array.isArray(roots)) bridge.seedAgents(roots);
    } catch (error) {
      log.warn(`cannot seed live agents: ${String(error?.message ?? error)}`);
    }
  };
  if (typeof ctx.inject === 'function') {
    try {
      ctx.inject(['agents'], (scope) => seed(scope.agents));
    } catch (error) {
      log.warn(`cannot wait for the agents service: ${String(error?.message ?? error)}`);
    }
  } else {
    seed(ctx.get?.('agents'));
  }

  // Device prompts are admitted through DSH's Host session controller, the
  // same service the desktop input box uses. It creates the ordinary user-rpc
  // message, resolves/reuses the addressed root Session, and returns after the
  // Agent accepts the prompt (not after the turn completes).
  if (typeof ctx.inject === 'function') {
    try {
      ctx.inject(['sessionController'], (scope) => {
        bridge.setSessionController(scope.sessionController);
        if (scope.sessionController) log.info('DSH prompt submission route ready');
        try {
          if (typeof scope.effect === 'function') {
            scope.effect(() => () => bridge.setSessionController(null), 'dsh-device-bridge: session controller');
          }
        } catch (error) {
          log.warn(`cannot attach session controller cleanup: ${String(error?.message ?? error)}`);
        }
      });
    } catch (error) {
      log.warn(`cannot wait for the session controller service: ${String(error?.message ?? error)}`);
    }
  } else {
    bridge.setSessionController(ctx.get?.('sessionController'));
  }

  // The browser half reports the Session selected in the DSH main view.
  // DSH's connection service owns the Host/Origin fence and owner-only
  // authentication for exact Fetch routes, so the handler only validates and
  // applies the focus value.
  if (typeof ctx.inject === 'function') {
    try {
      ctx.inject(['connection'], (scope) => {
        try {
          for (const route of CONSOLE_ROUTES) {
            try {
              scope.effect(() => scope.connection.fetch.register({
                path: route.path,
                methods: route.methods,
                requestBody: 'buffered',
                fetch: (request) => handleConsoleRequest(bridge, route.action, request),
              }), `dsh-device-bridge: console route ${route.action}`);
            } catch (error) {
              log.error(`cannot register DSH console route ${route.action}: ${String(error?.message ?? error)}`);
            }
          }
          scope.effect(() => scope.connection.fetch.register({
            path: '/api/dsh-device-bridge/focus',
            methods: ['POST'],
            requestBody: 'buffered',
            fetch: (request) => bridge.handleFocusRequest(request),
          }), 'dsh-device-bridge: focus route');
          log.info('DSH UI focus route ready');
          log.info('DSH device console routes ready');
        } catch (error) {
          log.error(`cannot register DSH UI focus route: ${String(error?.message ?? error)}`);
        }
      });
    } catch (error) {
      log.warn(`cannot wait for the connection service: ${String(error?.message ?? error)}`);
    }
  }

  try {
    ctx.effect(() => () => bridge.close(), 'dsh-device-bridge');
  } catch (error) {
    log.warn(`cannot attach lifecycle cleanup: ${String(error?.message ?? error)}`);
  }

  void bridge.start().catch((error) => {
    log.error(`bridge start failed: ${String(error?.stack ?? error)}`);
  });
}
