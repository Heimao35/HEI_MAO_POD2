import test from 'node:test';
import assert from 'node:assert/strict';

function createStore(initial) {
  let snapshot = initial;
  const listeners = new Set();
  return {
    getSnapshot: () => snapshot,
    subscribe(listener) {
      listeners.add(listener);
      return () => listeners.delete(listener);
    },
    set(value) {
      snapshot = value;
      for (const listener of [...listeners]) listener();
    },
  };
}

async function waitFor(predicate, timeoutMs = 1500) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    if (predicate()) return;
    await new Promise((resolve) => setTimeout(resolve, 10));
  }
  throw new Error('timed out waiting for focus report');
}

test('client half reports mainView selection, preserves it in its own console and registers the native panel', async (t) => {
  const moduleLoaderCalls = [];
  const fetchCalls = [];
  const cleanups = [];
  const slotRegistrations = [];
  const injectedSlots = [];
  const localeRegistrations = [];
  const sessions = createStore({
    byId: {
      s1: { id: 's1', retainedBy: { mainView: 1 } },
      s2: { id: 's2', retainedBy: {} },
    },
  });
  const panelInfo = createStore({ activePanelId: null });
  const windowStub = {
    __ModuleLoader__: {
      load(spec) {
        moduleLoaderCalls.push(spec);
      },
    },
    addEventListener() {},
    removeEventListener() {},
  };
  const previous = {
    window: globalThis.window,
    document: globalThis.document,
    fetch: globalThis.fetch,
  };
  globalThis.window = windowStub;
  globalThis.document = { baseURI: 'http://127.0.0.1:59580/' };
  globalThis.fetch = async (url, init) => {
    fetchCalls.push({ url: String(url), body: JSON.parse(init.body) });
    return { ok: true, status: 204 };
  };
  t.after(() => {
    for (const cleanup of cleanups) cleanup?.();
    if (previous.window === undefined) delete globalThis.window;
    else globalThis.window = previous.window;
    if (previous.document === undefined) delete globalThis.document;
    else globalThis.document = previous.document;
    if (previous.fetch === undefined) delete globalThis.fetch;
    else globalThis.fetch = previous.fetch;
  });

  const url = new URL('../lib/client.js', import.meta.url).href;
  await import(`${url}?test=${Date.now()}-${Math.random()}`);
  assert.equal(moduleLoaderCalls.length, 1);
  assert.equal(moduleLoaderCalls[0].id, 'dsh-device-bridge');
  const reactStub = {
    createElement: () => null,
    useState: () => [],
    useEffect: () => {},
    useRef: () => ({ current: null }),
  };
  const exports = moduleLoaderCalls[0].factory((name) => {
    if (name === 'react') return reactStub;
    throw new Error(`client half must not require host-only modules: ${name}`);
  });
  assert.deepEqual(exports.inject, ['sessions', 'layout', 'slots', 'locale']);
  const ctx = {
    sessions: { list: sessions },
    layout: { panelInfo },
    slots: {
      inject(name, callback) {
        injectedSlots.push(name);
        callback();
        return () => {};
      },
      register(registration, component) {
        slotRegistrations.push({ registration, component });
        return () => {};
      },
    },
    locale: {
      register(namespace, dictionaries) {
        localeRegistrations.push({ namespace, dictionaries });
        return () => {};
      },
      bind() {
        return (key) => key;
      },
    },
    effect(fn) {
      const cleanup = fn();
      cleanups.push(cleanup);
    },
  };
  exports.apply(ctx);
  assert.deepEqual(injectedSlots, ['main', 'sidebar.panellist']);
  assert.deepEqual(localeRegistrations.map((entry) => entry.namespace), ['dshDeviceBridge']);
  assert.ok(localeRegistrations[0].dictionaries.zh['panel.label']);
  assert.ok(localeRegistrations[0].dictionaries.en['panel.label']);
  assert.equal(localeRegistrations[0].dictionaries.zh['test.button'], '测试按键');
  assert.equal(localeRegistrations[0].dictionaries.en['test.button'], 'Test button');
  const mainRegistration = slotRegistrations.find((entry) => entry.registration.name === 'main');
  const sidebarRegistration = slotRegistrations.find((entry) => entry.registration.name === 'sidebar.panellist');
  assert.equal(mainRegistration.registration.key, 'dsh-device-bridge-console');
  assert.equal(mainRegistration.registration.locale, 'dshDeviceBridge');
  assert.equal(sidebarRegistration.registration.id, 'dsh-device-bridge-console');
  assert.equal(sidebarRegistration.registration.order, 30);
  assert.equal(sidebarRegistration.registration.label(), 'panel.label');
  assert.equal(typeof mainRegistration.component, 'function');
  assert.equal(typeof sidebarRegistration.component, 'function');

  await waitFor(() => fetchCalls.length === 1);
  assert.equal(fetchCalls[0].url, 'http://127.0.0.1:59580/api/dsh-device-bridge/focus');
  assert.deepEqual(fetchCalls[0].body, { sessionId: 's1' });

  sessions.set({
    byId: {
      s1: { id: 's1', retainedBy: {} },
      s2: { id: 's2', retainedBy: { mainView: 1 } },
    },
  });
  await waitFor(() => fetchCalls.length === 2);
  assert.deepEqual(fetchCalls[1].body, { sessionId: 's2' });

  panelInfo.set({ activePanelId: 'plugins' });
  await waitFor(() => fetchCalls.length === 3);
  assert.deepEqual(fetchCalls[2].body, { sessionId: null });

  panelInfo.set({ activePanelId: null });
  await waitFor(() => fetchCalls.length === 4);
  assert.deepEqual(fetchCalls[3].body, { sessionId: 's2' });

  // Opening this plugin's own console is a management view: it must not clear
  // the device's mirrored session. Session changes while it is open are also
  // not reported until the console is left.
  panelInfo.set({ activePanelId: 'dsh-device-bridge-console' });
  await new Promise((resolve) => setTimeout(resolve, 120));
  assert.equal(fetchCalls.length, 4);
  sessions.set({
    byId: {
      s1: { id: 's1', retainedBy: { mainView: 1 } },
      s2: { id: 's2', retainedBy: {} },
    },
  });
  await new Promise((resolve) => setTimeout(resolve, 120));
  assert.equal(fetchCalls.length, 4);

  panelInfo.set({ activePanelId: null });
  await waitFor(() => fetchCalls.length === 5);
  assert.deepEqual(fetchCalls[4].body, { sessionId: 's1' });

  // The store notifies for unrelated content changes. The selected ID is
  // unchanged, so no redundant request is sent.
  sessions.set({
    byId: {
      s1: { id: 's1', retainedBy: { mainView: 1 }, title: 'changed' },
      s2: { id: 's2', retainedBy: {} },
    },
  });
  await new Promise((resolve) => setTimeout(resolve, 150));
  assert.equal(fetchCalls.length, 5);

  for (const cleanup of cleanups) cleanup?.();
  sessions.set({
    byId: {
      s1: { id: 's1', retainedBy: { mainView: 1 } },
      s2: { id: 's2', retainedBy: {} },
    },
  });
  await new Promise((resolve) => setTimeout(resolve, 120));
  assert.equal(fetchCalls.length, 5);
});
