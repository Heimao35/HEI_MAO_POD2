import test from 'node:test';
import assert from 'node:assert/strict';
import { ApprovalBroker } from '../lib/approval-broker.js';

function request(id = 's1', signal = new AbortController().signal) {
  return { agent: { session: { id }, id }, signal, toolName: 'pwsh', callId: 'c1' };
}

function setup(overrides = {}) {
  const sent = [];
  const closed = [];
  const questionSent = [];
  const questionClosed = [];
  let nextCalls = 0;
  const state = { deviceReady: true, current: 's1', send: true };
  const broker = new ApprovalBroker({
    isDeviceReady: () => state.deviceReady,
    isCurrentSession: (id) => id === state.current,
    buildPrompt: () => ({ ok: true, prompt: { id: 'p1', title: 'Allow?', tool: 'pwsh', text: 'dir' } }),
    sendPrompt: (prompt) => { sent.push(prompt); return state.send; },
    closePrompt: (id, outcome) => closed.push({ id, outcome }),
    buildQuestionPrompt: () => ({
      ok: true,
      prompt: {
        id: 'q1',
        questions: [{
          id: 'mode',
          question: 'Proceed?',
          multiSelect: false,
          options: [{ label: 'Yes' }, { label: 'No' }],
        }],
      },
    }),
    sendQuestionPrompt: (prompt) => { questionSent.push(prompt); return state.send; },
    closeQuestionPrompt: (id, outcome) => questionClosed.push({ id, outcome }),
    ...overrides,
  });
  const next = () => {
    nextCalls += 1;
    return Promise.resolve('desktop');
  };
  return {
    broker,
    sent,
    closed,
    questionSent,
    questionClosed,
    state,
    next,
    calls: () => nextCalls,
  };
}

function questionRequest(id = 's1', signal = new AbortController().signal) {
  return {
    agent: { session: { id }, id },
    signal,
    wait: { callId: 'ask-1' },
    questions: [{ id: 'mode', question: 'Proceed?', options: [{ label: 'Yes' }, { label: 'No' }] }],
  };
}

test('a device-owned request is answered once and never reaches the desktop chain', async () => {
  const { broker, sent, closed, next, calls } = setup();
  const promise = broker.handleRequest(request(), next);
  assert.equal(sent.length, 1);
  assert.equal(calls(), 0);

  assert.deepEqual(broker.handleDeviceDecision('p1', 'allow'), { ok: true, outcome: 'allowed-once' });
  assert.equal(await promise, 'allowed-once');
  assert.equal(calls(), 0);
  assert.deepEqual(closed, [{ id: 'p1', outcome: 'allowed' }]);
  assert.equal(broker.handleDeviceDecision('p1', 'deny').code, 'stale_approval');
});

test('deny is one-shot rejected, and queued requests are presented in order', async () => {
  const { broker, sent, next } = setup();
  const first = broker.handleRequest(request(), next);
  const second = broker.handleRequest(request(), next);
  assert.equal(sent.length, 1);
  assert.deepEqual(broker.handleDeviceDecision('p1', 'deny'), { ok: true, outcome: 'rejected' });
  assert.equal(await first, 'rejected');
  // The second prompt reuses the fake id only because this test's buildPrompt is fixed.
  assert.equal(sent.length, 2);
  assert.deepEqual(broker.handleDeviceDecision('p1', 'allow'), { ok: true, outcome: 'allowed-once' });
  assert.equal(await second, 'allowed-once');
  assert.equal(sent.length, 2);
});

test('device loss delegates the active decision to the normal DSH chain', async () => {
  const { broker, closed, next, calls, state } = setup();
  const promise = broker.handleRequest(request(), next);
  state.deviceReady = false;
  await broker.delegateAll('device_disconnected');
  assert.equal(await promise, 'desktop');
  assert.equal(calls(), 1);
  assert.deepEqual(closed, [{ id: 'p1', outcome: 'delegated' }]);
});

test('signal cancellation closes the prompt without approving or delegating', async () => {
  const controller = new AbortController();
  const { broker, closed, next, calls } = setup();
  const promise = broker.handleRequest(request('s1', controller.signal), next);
  controller.abort();
  assert.equal(await promise, 'cancelled');
  assert.equal(calls(), 0);
  assert.deepEqual(closed, [{ id: 'p1', outcome: 'cancelled' }]);
});

test('requests outside the mirrored session stay on the desktop path', async () => {
  const { broker, sent, next, calls, state } = setup();
  state.current = 'other';
  assert.equal(await broker.handleRequest(request(), next), 'desktop');
  assert.equal(sent.length, 0);
  assert.equal(calls(), 1);
});

test('plugin unload cancels pending approvals without waiting on a desktop popup', async () => {
  const { broker, closed, next, calls } = setup();
  const pending = broker.handleRequest(request(), next);
  broker.close();
  assert.equal(await pending, 'cancelled');
  assert.equal(calls(), 0);
  assert.deepEqual(closed, [{ id: 'p1', outcome: 'cancelled' }]);
});

test('send failure and stop cancellation both fail safely', async () => {
  const { broker, next, calls, state } = setup();
  state.send = false;
  assert.equal(await broker.handleRequest(request(), next), 'desktop');
  assert.equal(calls(), 1);

  state.send = true;
  const pending = broker.handleRequest(request(), next);
  assert.equal(broker.cancelForSession('s1'), true);
  assert.equal(await pending, 'cancelled');
  assert.equal(calls(), 1);
});

test('questions share the prompt queue, validate labels and resolve the answer batch', async () => {
  const { broker, sent, questionSent, questionClosed, next, calls } = setup();
  const approval = broker.handleRequest(request(), next);
  const question = broker.handleQuestionRequest(questionRequest(), next);
  assert.equal(sent.length, 1, 'the approval is presented first');
  assert.equal(questionSent.length, 0, 'the question waits for the active prompt');

  assert.deepEqual(broker.handleDeviceDecision('p1', 'allow'), { ok: true, outcome: 'allowed-once' });
  assert.equal(await approval, 'allowed-once');
  assert.equal(questionSent.length, 1);
  assert.equal(broker.activePromptForView(), null);
  assert.equal(broker.activeQuestionForView().id, 'q1');

  assert.deepEqual(
    broker.handleDeviceQuestionAnswer('q1', [{ id: 'mode', selected: ['Not offered'] }]),
    { ok: false, code: 'invalid_question_answer', reason: 'unknown_selection' },
  );
  assert.equal(questionSent.length, 1, 'an invalid answer leaves the prompt active');
  assert.deepEqual(broker.handleDeviceQuestionAnswer('q1', [{ id: 'mode', selected: ['Yes'] }]), { ok: true });
  assert.deepEqual(await question, { answers: [{ id: 'mode', selected: ['Yes'] }] });
  assert.equal(calls(), 0);
  assert.deepEqual(questionClosed, [{ id: 'q1', outcome: 'answered' }]);
  assert.equal(broker.handleDeviceQuestionAnswer('q1', [{ id: 'mode', selected: ['No'] }]).code, 'stale_question');
});

test('a cancelled question rejects, closes its prompt and never reaches desktop', async () => {
  const controller = new AbortController();
  const { broker, questionClosed, next, calls } = setup();
  const pending = broker.handleQuestionRequest(questionRequest('s1', controller.signal), next);
  controller.abort(new Error('stop now'));
  await assert.rejects(pending, (error) => error.message === 'stop now');
  assert.equal(calls(), 0);
  assert.deepEqual(questionClosed, [{ id: 'q1', outcome: 'cancelled' }]);
});

test('stopping the current session cancels a pending question without reaching desktop', async () => {
  const { broker, questionClosed, next, calls } = setup();
  const pending = broker.handleQuestionRequest(questionRequest(), next);
  assert.equal(broker.cancelForSession('s1'), true);
  await assert.rejects(pending, (error) => error.message === 'ask_user_question was cancelled');
  assert.equal(calls(), 0);
  assert.deepEqual(questionClosed, [{ id: 'q1', outcome: 'cancelled' }]);
});

test('device loss delegates a pending question to the normal DSH answerer', async () => {
  const { broker, questionClosed, state } = setup();
  let calls = 0;
  const desktopAnswer = { answers: [{ id: 'mode', selected: ['No'] }] };
  const desktopNext = () => {
    calls += 1;
    return Promise.resolve(desktopAnswer);
  };
  const pending = broker.handleQuestionRequest(questionRequest(), desktopNext);
  state.deviceReady = false;
  await broker.delegateAll('device_disconnected');
  assert.deepEqual(await pending, desktopAnswer);
  assert.equal(calls, 1);
  assert.deepEqual(questionClosed, [{ id: 'q1', outcome: 'delegated' }]);
});

test('plugin unload rejects a pending question instead of waiting on a desktop prompt', async () => {
  const { broker, questionClosed, next, calls } = setup();
  const pending = broker.handleQuestionRequest(questionRequest(), next);
  broker.close();
  await assert.rejects(pending, (error) => error.message === 'ask_user_question was cancelled');
  assert.equal(calls(), 0);
  assert.deepEqual(questionClosed, [{ id: 'q1', outcome: 'cancelled' }]);
});
