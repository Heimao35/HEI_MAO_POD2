import test from 'node:test';
import assert from 'node:assert/strict';
import { SessionMirror } from '../lib/session-mirror.js';

function makeAgent(id, { status = 'running', title = `Task ${id}`, cwd = '/workspace' } = {}) {
  return {
    id,
    status,
    session: {
      id,
      seq: 0,
      title,
      header: { cwd },
    },
    cancel() {},
  };
}

function userEvent(seq, text, source = 'user') {
  return {
    seq,
    type: 'user/message',
    data: {
      role: 'user',
      source: { kind: source },
      content: [{ type: 'text', text }],
    },
  };
}

test('mirror projects user, assistant, tool call and tool result into one timeline', () => {
  const ops = [];
  const resets = [];
  const mirror = new SessionMirror({
    getTitle: () => 'Fix the build',
    hooks: {
      onOps: (value) => ops.push(...value),
      onReset: () => resets.push(true),
    },
  });
  const agent = makeAgent('s1');
  mirror.seedAgents([agent]);
  assert.equal(mirror.getCurrentId(), 's1');
  assert.equal(resets.length, 1);
  assert.match(mirror.getCurrentBinding(), /^[a-f0-9]{32}$/);

  mirror.handleSessionEvent(agent.session, userEvent(1, 'Please fix the build'));
  mirror.handleSessionEvent(agent.session, {
    seq: 2,
    type: 'assistant/message',
    data: {
      message: {
        content: [
          { type: 'reasoning', text: 'hidden' },
          { type: 'text', text: 'I am checking the project first.' },
          { type: 'tool-call', id: 'c1', name: 'pwsh', arguments: '{"command":"dir"}' },
        ],
      },
    },
  });
  mirror.handleSessionEvent(agent.session, {
    seq: 3,
    type: 'tool/call',
    data: { callId: 'c1', name: 'pwsh', arguments: { command: 'dir', workdir: '/workspace' } },
  });
  mirror.handleSessionEvent(agent.session, {
    seq: 4,
    type: 'tool/result',
    data: {
      message: {
        toolCallId: 'c1',
        isError: false,
        content: [{ type: 'text', text: 'a large output that is not mirrored' }],
      },
    },
  });

  const view = mirror.getView();
  assert.equal(view.session.title, 'Fix the build');
  assert.equal(view.items.length, 3);
  assert.deepEqual(view.items[0], { id: 'user:1', kind: 'user', title: '用户', text: 'Please fix the build' });
  assert.equal(view.items[1].kind, 'assistant');
  assert.equal(view.items[1].text, 'I am checking the project first.');
  assert.equal(view.items[2].id, 'tool:c1');
  assert.equal(view.items[2].kind, 'command');
  assert.equal(view.items[2].text, 'dir');
  assert.equal(view.items[2].state, 'done');
  assert.equal(view.items[2].result, undefined);
  assert.ok(ops.some((op) => op.op === 'upsert_item' && op.item.id === 'tool:c1' && op.item.state === 'running'));

  const context = mirror.getApprovalContext('s1', 'c1', 'pwsh');
  assert.deepEqual(context, {
    ok: true,
    tool: 'pwsh',
    text: 'dir',
    cwd: '/workspace',
    complete: true,
    hasCommand: true,
  });
});

test('a direct prompt moves the device view and background activity does not', () => {
  const before = [];
  const resets = [];
  const mirror = new SessionMirror({
    getTitle: (session) => session.title,
    hooks: {
      onBeforeSessionChange: (next) => before.push(next),
      onReset: () => resets.push(true),
    },
  });
  const first = makeAgent('s1');
  const second = makeAgent('s2', { status: 'idle' });
  mirror.seedAgents([first]);
  mirror.handleAgentCreated(second);
  assert.equal(mirror.getCurrentId(), 's1');

  mirror.handleSessionEvent(second.session, userEvent(1, 'A background prompt', 'goal'));
  assert.equal(mirror.getCurrentId(), 's1');

  mirror.handleSessionEvent(second.session, userEvent(2, 'Now work on this'));
  assert.equal(mirror.getCurrentId(), 's2');
  assert.deepEqual(before, ['s2']);
  assert.equal(resets.length, 2);
  assert.equal(mirror.getApprovalContext('s2', 'missing', 'pwsh').reason, 'tool_call_not_found');
  assert.equal(mirror.getApprovalContext('s2', undefined, 'pwsh').reason, 'missing_tool_context');
});

test('timeline is bounded and removal is published before the replacement', () => {
  const ops = [];
  const mirror = new SessionMirror({
    maxItems: 2,
    hooks: { onOps: (value) => ops.push(...value) },
  });
  const agent = makeAgent('s1');
  mirror.seedAgents([agent]);
  mirror.handleSessionEvent(agent.session, userEvent(1, 'one'));
  mirror.handleSessionEvent(agent.session, userEvent(2, 'two'));
  ops.length = 0;
  mirror.handleSessionEvent(agent.session, userEvent(3, 'three'));
  assert.deepEqual(mirror.getView().items.map((item) => item.id), ['user:2', 'user:3']);
  assert.equal(ops[0].op, 'remove_item');
  assert.equal(ops[1].op, 'upsert_item');
});

test('a tool call with oversized arguments is not offered for device approval', () => {
  const mirror = new SessionMirror();
  const agent = makeAgent('s1');
  mirror.seedAgents([agent]);
  mirror.handleSessionEvent(agent.session, {
    seq: 1,
    type: 'tool/call',
    data: { callId: 'big', name: 'write', arguments: { path: 'x.txt', content: 'a'.repeat(3000) } },
  });
  const context = mirror.getApprovalContext('s1', 'big', 'write');
  assert.equal(context.ok, false);
  assert.equal(context.reason, 'tool_context_incomplete');
});

test('UI focus is authoritative over prompts, background status and fallback', () => {
  const before = [];
  const resets = [];
  const mirror = new SessionMirror({
    hooks: {
      onBeforeSessionChange: (next) => before.push(next),
      onReset: () => resets.push(true),
    },
  });
  const first = makeAgent('s1');
  const second = makeAgent('s2', { status: 'idle' });
  mirror.seedAgents([first]);
  mirror.handleAgentCreated(second);
  assert.equal(mirror.getCurrentId(), 's1');

  assert.equal(mirror.setFocusedSession('s2'), true);
  assert.equal(mirror.getCurrentId(), 's2');
  assert.deepEqual(before, ['s2']);

  // A prompt in another session must not move an explicitly focused view.
  mirror.handleSessionEvent(first.session, userEvent(1, 'background prompt'));
  assert.equal(mirror.getCurrentId(), 's2');

  // Focusing a not-yet-live session clears the view; when that root appears
  // it becomes the current session without a prompt.
  assert.equal(mirror.setFocusedSession('s3'), true);
  assert.equal(mirror.getCurrentId(), null);
  const third = makeAgent('s3', { status: 'idle' });
  mirror.handleAgentCreated(third);
  assert.equal(mirror.getCurrentId(), 's3');

  // A different running root does not steal focus.
  mirror.handleAgentStatus(first, 'running');
  assert.equal(mirror.getCurrentId(), 's3');

  // Removing the focused session clears rather than falling back.
  mirror.handleSessionDisposed(third.session);
  assert.equal(mirror.getCurrentId(), null);
  mirror.handleSessionEvent(first.session, userEvent(2, 'another prompt'));
  assert.equal(mirror.getCurrentId(), null);

  // A later explicit focus selection wins again.
  assert.equal(mirror.setFocusedSession('s2'), true);
  assert.equal(mirror.getCurrentId(), 's2');
  mirror.handleSessionEvent(first.session, userEvent(3, 'still not this one'));
  assert.equal(mirror.getCurrentId(), 's2');
  assert.ok(resets.length >= 5);
});

test('removing the current session falls back and run/title updates are projected', () => {
  const before = [];
  const resets = [];
  const ops = [];
  const mirror = new SessionMirror({
    hooks: {
      onBeforeSessionChange: (next) => before.push(next),
      onReset: () => resets.push(true),
      onOps: (value) => ops.push(...value),
    },
  });
  const first = makeAgent('s1');
  const second = makeAgent('s2', { status: 'idle' });
  mirror.seedAgents([first, second]);
  assert.equal(mirror.getCurrentId(), 's1');
  mirror.handleAgentStatus(first, 'idle');
  mirror.handleAgentStatus(second, 'running');
  assert.ok(ops.some((op) => op.op === 'set_run_state' && op.state === 'idle'));
  mirror.handleSessionEvent(second.session, { seq: 9, type: 'session/title', data: { title: 'New title' } });
  mirror.handleSessionDisposed(first.session);
  assert.equal(mirror.getCurrentId(), 's2');
  assert.equal(mirror.getView().session.title, 'New title');
  assert.deepEqual(before, ['s2']);
  assert.ok(resets.length >= 2);
});
