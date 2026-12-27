import test from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { apply } from '../lib/index.js';
import { CONSOLE_ROUTES } from '../lib/console-api.js';

test('host entrypoint registers approvals, the focus route, the in-DSH console routes and the PC-side bridge', async () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'dsh-device-bridge-entry-'));
  const previous = {
    home: process.env.DSH_HOME,
    data: process.env.DSH_DEVICE_BRIDGE_DATA_DIR,
    discovery: process.env.DSH_DEVICE_BRIDGE_DISCOVERY_PORT,
    admin: process.env.DSH_DEVICE_BRIDGE_ADMIN_PORT,
    name: process.env.DSH_DEVICE_BRIDGE_PC_NAME,
  };
  process.env.DSH_HOME = dir;
  process.env.DSH_DEVICE_BRIDGE_DATA_DIR = path.join(dir, 'device-bridge');
  process.env.DSH_DEVICE_BRIDGE_DISCOVERY_PORT = '47320';
  process.env.DSH_DEVICE_BRIDGE_ADMIN_PORT = '0';
  process.env.DSH_DEVICE_BRIDGE_PC_NAME = 'Entry Test PC';
  const events = [];
  const routes = [];
  const cleanups = [];
  const logs = [];
  const injections = [];
  const originalLog = console.log;
  const originalWarn = console.warn;
  console.log = (...args) => logs.push(args.join(' '));
  console.warn = (...args) => logs.push(args.join(' '));
  const ctx = {
    on(name, listener, options) {
      events.push({ name, listener, options });
      return () => true;
    },
    get() {
      return undefined;
    },
    effect(fn) {
      const cleanup = fn();
      if (typeof cleanup === 'function') cleanups.push(cleanup);
    },
    inject(names, callback) {
      injections.push(names.join(','));
      if (names.includes('connection')) {
        const routeScope = {
          connection: {
            fetch: {
              register(route) {
                routes.push(route);
                return () => {};
              },
            },
          },
          effect(fn) {
            const cleanup = fn();
            if (typeof cleanup === 'function') cleanups.push(cleanup);
          },
        };
        callback(routeScope);
      } else if (names.includes('agents')) {
        callback({ agents: { roots: () => [] } });
      } else if (names.includes('sessionController')) {
        callback({
          sessionController: {
            async prompt() {
              return { accepted: true };
            },
          },
        });
      }
    },
  };
  try {
    apply(ctx);
    const approval = events.find((event) => event.name === 'approval/request');
    assert.ok(approval, 'approval listener was not registered');
    assert.equal(approval.options.prepend, true);
    assert.equal(approval.options.global, true);
    const questions = events.find((event) => event.name === 'user-questions/request');
    assert.ok(questions, 'user-question listener was not registered');
    assert.equal(questions.options.prepend, true);
    assert.equal(questions.options.global, true);
    assert.ok(events.some((event) => event.name === 'session/event'));
    assert.ok(injections.some((names) => names.includes('sessionController')));
    assert.ok(injections.some((names) => names.includes('agents')));
    assert.ok(injections.some((names) => names.includes('connection')));
    assert.equal(routes.length, CONSOLE_ROUTES.length + 1);
    const focus = routes.find((route) => route.path === '/api/dsh-device-bridge/focus');
    assert.ok(focus);
    assert.deepEqual(focus.methods, ['POST']);
    assert.equal(focus.requestBody, 'buffered');
    assert.equal(typeof focus.fetch, 'function');
    for (const expected of CONSOLE_ROUTES) {
      const route = routes.find((entry) => entry.path === expected.path);
      assert.ok(route, `missing console route ${expected.path}`);
      assert.deepEqual(route.methods, expected.methods);
      assert.equal(route.requestBody, 'buffered');
      assert.equal(typeof route.fetch, 'function');
    }
    await new Promise((resolve) => setTimeout(resolve, 150));
    assert.ok(fs.existsSync(path.join(dir, 'device-bridge', 'admin-url.txt')));
    assert.equal(fs.existsSync(path.join(dir, 'device-bridge', 'server-cert.pem')), false);

    const stateRoute = routes.find((route) => route.path === '/api/dsh-device-bridge/console/state');
    const response = await stateRoute.fetch(new Request('http://127.0.0.1/api/dsh-device-bridge/console/state', { method: 'GET' }));
    assert.equal(response.status, 200);
    const state = await response.json();
    assert.equal(state.device.paired, false);
    assert.ok(state.network && Number.isInteger(state.network.discoveryPort));
  } finally {
    for (const cleanup of cleanups) await cleanup();
    console.log = originalLog;
    console.warn = originalWarn;
    if (previous.home === undefined) delete process.env.DSH_HOME; else process.env.DSH_HOME = previous.home;
    if (previous.data === undefined) delete process.env.DSH_DEVICE_BRIDGE_DATA_DIR; else process.env.DSH_DEVICE_BRIDGE_DATA_DIR = previous.data;
    if (previous.discovery === undefined) delete process.env.DSH_DEVICE_BRIDGE_DISCOVERY_PORT; else process.env.DSH_DEVICE_BRIDGE_DISCOVERY_PORT = previous.discovery;
    if (previous.admin === undefined) delete process.env.DSH_DEVICE_BRIDGE_ADMIN_PORT; else process.env.DSH_DEVICE_BRIDGE_ADMIN_PORT = previous.admin;
    if (previous.name === undefined) delete process.env.DSH_DEVICE_BRIDGE_PC_NAME; else process.env.DSH_DEVICE_BRIDGE_PC_NAME = previous.name;
    fs.rmSync(dir, { recursive: true, force: true });
  }
});
