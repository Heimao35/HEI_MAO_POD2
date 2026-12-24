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

test('client half reports mainView selection and clears when a global panel is focused', async (t) => {
  const moduleLoaderCalls = [];
  const fetchCalls = [];
  const cleanups = [];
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
  const exports = moduleLoaderCalls[0].factory(() => {
    throw new Error('client half must not require host-only modules');
  });
  assert.deepEqual(exports.inject, ['sessions', 'layout']);
  const ctx = {
    sessions: { list: sessions },
    layout: { panelInfo },
    effect(fn) {
      const cleanup = fn();
      cleanups.push(cleanup);
    },
  };
  exports.apply(ctx);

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

  // The store notifies for unrelated content changes. The selected ID is
  // unchanged, so no redundant request is sent.
  sessions.set({
    byId: {
      s1: { id: 's1', retainedBy: {} },
      s2: { id: 's2', retainedBy: { mainView: 1 }, title: 'changed' },
    },
  });
  await new Promise((resolve) => setTimeout(resolve, 150));
  assert.equal(fetchCalls.length, 4);

  for (const cleanup of cleanups) cleanup?.();
  sessions.set({
    byId: {
      s1: { id: 's1', retainedBy: { mainView: 1 } },
      s2: { id: 's2', retainedBy: {} },
    },
  });
  await new Promise((resolve) => setTimeout(resolve, 120));
  assert.equal(fetchCalls.length, 4);
});
