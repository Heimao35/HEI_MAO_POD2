import test from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { apply } from '../lib/index.js';

test('host entrypoint registers the approval listener, focus route and PC-side bridge', async () => {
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
      }
    },
  };
  try {
    apply(ctx);
    const approval = events.find((event) => event.name === 'approval/request');
    assert.ok(approval, 'approval listener was not registered');
    assert.equal(approval.options.prepend, true);
    assert.equal(approval.options.global, true);
    assert.ok(events.some((event) => event.name === 'session/event'));
    assert.equal(routes.length, 1);
    assert.equal(routes[0].path, '/api/dsh-device-bridge/focus');
    assert.deepEqual(routes[0].methods, ['POST']);
    assert.equal(routes[0].requestBody, 'buffered');
    assert.equal(typeof routes[0].fetch, 'function');
    await new Promise((resolve) => setTimeout(resolve, 150));
    assert.ok(fs.existsSync(path.join(dir, 'device-bridge', 'admin-url.txt')));
    assert.equal(fs.existsSync(path.join(dir, 'device-bridge', 'server-cert.pem')), false);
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
