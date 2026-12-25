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

function userEvent(seq, text, { id = null, source = 'user', time = Date.now() } = {}) {
  return {
    seq,
    time,
    type: 'user/message',
    data: {
      ...(id ? { id } : {}),
      role: 'user',
      source: { kind: source },
      content: [{ type: 'text', text }],
    },
  };
}

function inboxEvent(seq, messages, { target = 'next-turn', source = 'user', time = Date.now() } = {}) {
  return {
    seq,
    time,
    type: 'agent/inbox/spliced',
    data: {
      target,
      inserted: messages.map((message) => ({
        ...(message.id ? { id: message.id } : {}),
        role: 'user',
        source: { kind: source },
        content: [{ type: 'text', text: message.text }],
      })),
    },
  };
}

function event(type, data, seq, time = Date.now()) {
  return { type, seq, time, data };
}

function assistantEvent(turn, step, seq, time, content) {
  return event('assistant/message', {
    turn,
    step,
    message: { role: 'assistant', content },
  }, seq, time);
}

function toolCallEvent(turn, step, seq, time, callId, name, args = {}) {
  return event('tool/call', {
    turn,
    step,
    callId,
    name,
    arguments: args,
  }, seq, time);
}

function toolResultEvent(turn, step, seq, time, callId, { isError = false, text = 'result', meta } = {}) {
  return event('tool/result', {
    turn,
    step,
    ...(meta !== undefined ? { meta } : {}),
    message: {
      role: 'tool',
      toolCallId: callId,
      isError,
      content: [{ type: 'text', text }],
    },
  }, seq, time);
}

function stepDtoKeys(step) {
  return Object.keys(step).sort().join(',');
}

function getAllPages(mirror) {
  const view = mirror.getView();
  const pages = [];
  for (let page = 0; page < view.pageCount; page += 1) {
    const result = mirror.getCurrentPage({ binding: view.binding, turn: view.turn, page });
    assert.equal(result.ok, true);
    pages.push(result.items);
  }
  return pages;
}

test('mirror shows the direct prompt, command summary, thinking/tool steps and paged final answer', () => {
  const ops = [];
  const metas = [];
  const turnResets = [];
  const mirror = new SessionMirror({
    hooks: {
      onOps: (value) => ops.push(...value),
      onViewMeta: (meta) => metas.push(meta),
      onTurnReset: () => turnResets.push(true),
    },
  });
  const agent = makeAgent('s1');
  mirror.seedAgents([agent]);
  const base = Date.now();
  const prompt = 'Please run the test suite';

  mirror.handleSessionEvent(agent.session, inboxEvent(1, [{ id: 'u1', text: prompt }], { time: base }));
  mirror.handleSessionEvent(agent.session, event('turn/start', { turn: 1 }, 2, base + 1));
  assert.equal(turnResets.length, 1);

  // The direct user/message event repeats the inbox prompt; it must not add a
  // second prompt block or reset the turn again.
  mirror.handleSessionEvent(agent.session, userEvent(3, prompt, { id: 'u1', time: base + 2 }));
  assert.equal(turnResets.length, 1);

  let view = mirror.getView();
  assert.equal(view.turn, 1);
  assert.equal(view.pageCount, 1);
  assert.deepEqual(getAllPages(mirror)[0], [{ kind: 'text', role: 'user', text: prompt }]);

  mirror.handleSessionEvent(agent.session, event('step/start', { turn: 1, step: 1 }, 4, base + 20));
  mirror.handleSessionEvent(agent.session, assistantEvent(1, 1, 5, base + 1_020, [
    { type: 'reasoning', text: 'hidden reasoning' },
    { type: 'text', text: 'Checking the project.' },
    { type: 'tool-call', id: 'c1', name: 'pwsh', arguments: '{"command":"npm test -- --secret"}' },
  ]));
  mirror.handleSessionEvent(agent.session, toolCallEvent(1, 1, 6, base + 1_100, 'c1', 'pwsh', {
    command: 'npm test -- --secret',
    description: 'Run the test suite',
    workdir: '/workspace',
  }));
  mirror.handleSessionEvent(agent.session, toolResultEvent(1, 1, 7, base + 2_100, 'c1', {
    text: 'a large secret output',
  }));
  mirror.handleSessionEvent(agent.session, event('step/end', { turn: 1, step: 1 }, 8, base + 2_200));
  mirror.handleSessionEvent(agent.session, event('step/start', { turn: 1, step: 2 }, 9, base + 2_300));
  mirror.handleSessionEvent(agent.session, assistantEvent(1, 2, 10, base + 3_300, [
    { type: 'reasoning', text: 'finishing' },
    { type: 'text', text: '最终答案\n第二行' },
  ]));
  mirror.handleSessionEvent(agent.session, event('turn/end', {
    turn: 1,
    reason: { kind: 'completed' },
  }, 11, base + 3_400));

  view = mirror.getView();
  assert.equal(view.session.title, 'Task s1');
  assert.equal(view.turn, 1);
  assert.equal(view.pageCount, 2);
  assert.equal(view.latestPage, 1);
  assert.deepEqual(view.steps.map((step) => step.label), ['思考', '运行命令', '思考']);
  assert.deepEqual(view.steps.map((step) => step.state), ['done', 'done', 'done']);
  assert.deepEqual(view.steps.map((step) => step.page), [0, 0, 0]);
  assert.equal(view.steps[1].id, 'tool:c1');
  assert.equal(view.steps[1].detail, 'Run the test suite');
  assert.equal(view.steps[0].detail, undefined);
  assert.deepEqual(view.finalAnswer, { turn: 1, text: '最终答案\n第二行' });

  const pages = getAllPages(mirror);
  assert.equal(pages.length, 2);
  assert.deepEqual(pages[0][0], { kind: 'text', role: 'user', text: prompt });
  assert.deepEqual(pages[1], [{ kind: 'text', role: 'answer', text: '最终答案\n第二行' }]);
  assert.deepEqual(pages[0].filter((item) => item.kind === 'step').map((item) => item.label), ['思考', '运行命令', '思考']);

  assert.ok(metas.some((meta) => meta.changedPages.includes(1)));
  assert.ok(metas.every((meta) => meta.binding === view.binding && meta.turn === 1));

  const upserted = ops.filter((op) => op.op === 'upsert_step');
  assert.ok(upserted.some((op) => op.step.label === '思考' && op.step.state === 'running'));
  assert.ok(upserted.some((op) => op.step.label === '运行命令' && op.step.state === 'done'));
  assert.ok(upserted.every((op) => op.step.page === 0));
  assert.ok(upserted.every((op) => {
    const baseKeys = stepDtoKeys(op.step);
    return baseKeys === 'durationMs,id,label,page,state'
      || baseKeys === 'detail,durationMs,id,label,page,state';
  }));
  assert.equal(ops.some((op) => op.op === 'remove_step' || op.op === 'set_omitted_steps'), false);
  assert.equal(JSON.stringify(ops).includes('npm test'), false, 'tool command text must stay off the device');
  assert.equal(JSON.stringify(ops).includes('large secret output'), false, 'tool results must stay off the device');
  assert.equal(JSON.stringify(ops).includes('Checking the project.'), false, 'intermediate assistant text must stay off the device');
  assert.equal(JSON.stringify(pages).includes('npm test'), false);
  assert.equal(JSON.stringify(pages).includes('secret output'), false);

  const context = mirror.getApprovalContext('s1', 'c1', 'pwsh');
  assert.deepEqual(context, {
    ok: true,
    tool: 'pwsh',
    text: 'npm test -- --secret',
    cwd: '/workspace',
    complete: true,
    hasCommand: true,
  });

  assert.equal(mirror.getCurrentPage({ binding: 'wrong', turn: 1, page: 0 }).code, 'stale_view');
  assert.equal(mirror.getCurrentPage({ binding: view.binding, turn: 1, page: 9 }).code, 'invalid_page');
  assert.equal(mirror.getCurrentPage({ binding: view.binding, turn: 2, page: 0 }).code, 'stale_view');
});

test('all thinking and tool steps are retained and page indexes stay stable', () => {
  const ops = [];
  const metas = [];
  const mirror = new SessionMirror({
    hooks: {
      onOps: (value) => ops.push(...value),
      onViewMeta: (meta) => metas.push(meta),
    },
  });
  const agent = makeAgent('s1');
  mirror.seedAgents([agent]);
  const base = Date.now();
  mirror.handleSessionEvent(agent.session, event('turn/start', { turn: 1 }, 1, base));

  const events = [];
  for (let index = 0; index < 130; index += 1) {
    events.push(toolCallEvent(1, 1, index + 2, base + index + 1, `c${index}`, 'pwsh', {
      command: `command-${index}`,
    }));
  }
  for (const call of events) mirror.handleSessionEvent(agent.session, call);

  const view = mirror.getView();
  assert.equal(view.steps.length, 130);
  assert.equal(view.pageCount, 2);
  assert.equal(view.latestPage, 1);
  assert.deepEqual(view.steps.slice(0, 128).map((step) => step.page), Array(128).fill(0));
  assert.deepEqual(view.steps.slice(128).map((step) => step.page), [1, 1]);

  const pages = getAllPages(mirror);
  assert.equal(pages[0].length, 128);
  assert.equal(pages[1].length, 2);
  assert.equal(pages.flat().filter((item) => item.kind === 'step').length, 130);
  assert.equal(ops.some((op) => op.op === 'remove_step' || op.op === 'set_omitted_steps'), false);
  assert.ok(metas.some((meta) => meta.changedPages.includes(0)));
  assert.ok(metas.some((meta) => meta.changedPages.includes(1)));
  assert.equal(JSON.stringify(ops).includes('command-'), false);
});

test('only a completed turn publishes the full final answer, and aborted or reasoning-only turns publish none', () => {
  const metas = [];
  const mirror = new SessionMirror({
    hooks: { onViewMeta: (meta) => metas.push(meta) },
  });
  const agent = makeAgent('s1');
  mirror.seedAgents([agent]);
  const base = Date.now();
  const answer = `最终答复 ${'内容'.repeat(4_000)}`;

  mirror.handleSessionEvent(agent.session, event('turn/start', { turn: 1 }, 1, base));
  mirror.handleSessionEvent(agent.session, event('step/start', { turn: 1, step: 1 }, 2, base + 10));
  mirror.handleSessionEvent(agent.session, assistantEvent(1, 1, 3, base + 500, [
    { type: 'reasoning', text: 'no final answer here' },
    { type: 'text', text: answer },
  ]));
  assert.equal(mirror.getView().finalAnswer, null, 'an answer is not published before turn/end');
  assert.equal(getAllPages(mirror).some((page) => page.some((item) => item.role === 'answer')), false);
  mirror.handleSessionEvent(agent.session, event('turn/end', {
    turn: 1,
    reason: { kind: 'completed' },
  }, 4, base + 600));

  const view = mirror.getView();
  assert.equal(view.finalAnswer.text, answer);
  const pages = getAllPages(mirror);
  const answerPages = pages.filter((page) => page.every((item) => item.kind === 'text' && item.role === 'answer'));
  assert.ok(answerPages.length > 1, 'a large answer spans several pages');
  assert.equal(answerPages.flat().map((item) => item.text).join(''), answer);
  assert.ok(pages[pages.length - 1].every((item) => item.kind === 'text' && item.role === 'answer'));
  assert.ok(metas.some((meta) => meta.changedPages.length > 1));

  mirror.handleSessionEvent(agent.session, event('turn/start', { turn: 2 }, 5, base + 700));
  mirror.handleSessionEvent(agent.session, event('step/start', { turn: 2, step: 1 }, 6, base + 710));
  mirror.handleSessionEvent(agent.session, assistantEvent(2, 1, 7, base + 900, [
    { type: 'reasoning', text: 'thinking only' },
  ]));
  mirror.handleSessionEvent(agent.session, assistantEvent(2, 1, 8, base + 910, [
    { type: 'text', text: 'second turn final text' },
  ]));
  mirror.handleSessionEvent(agent.session, event('turn/end', {
    turn: 2,
    reason: { kind: 'aborted' },
  }, 9, base + 920));
  const aborted = mirror.getView();
  assert.equal(aborted.finalAnswer, null);
  assert.equal(getAllPages(mirror).some((page) => page.some((item) => item.role === 'answer')), false);

  mirror.handleSessionEvent(agent.session, event('turn/start', { turn: 3 }, 10, base + 930));
  mirror.handleSessionEvent(agent.session, event('step/start', { turn: 3, step: 1 }, 11, base + 940));
  mirror.handleSessionEvent(agent.session, assistantEvent(3, 1, 12, base + 1_000, [
    { type: 'reasoning', text: 'only reasoning in the last assistant message' },
  ]));
  mirror.handleSessionEvent(agent.session, event('turn/end', {
    turn: 3,
    reason: { kind: 'completed' },
  }, 13, base + 1_010));
  assert.equal(mirror.getView().finalAnswer, null);
});

test('a direct prompt can repair a missing inbox event, while a queued next-turn prompt waits for the next turn', () => {
  const turnResets = [];
  const mirror = new SessionMirror({
    hooks: { onTurnReset: () => turnResets.push(true) },
  });
  const agent = makeAgent('s1');
  mirror.seedAgents([agent]);
  const base = Date.now();

  mirror.handleSessionEvent(agent.session, event('turn/start', { turn: 1 }, 1, base));
  mirror.handleSessionEvent(agent.session, event('step/start', { turn: 1, step: 1 }, 2, base + 10));
  mirror.handleSessionEvent(agent.session, userEvent(3, 'fallback prompt', { id: 'u1', time: base + 20 }));
  assert.equal(turnResets.length, 2, 'fallback prompt rebuilds the active turn via reset');
  let view = mirror.getView();
  assert.deepEqual(getAllPages(mirror)[0][0], { kind: 'text', role: 'user', text: 'fallback prompt' });
  assert.ok(view.steps.some((step) => step.label === '思考'));

  mirror.handleSessionEvent(agent.session, inboxEvent(4, [{ id: 'u2', text: 'next turn prompt' }], { time: base + 30 }));
  mirror.handleSessionEvent(agent.session, userEvent(5, 'next turn prompt', { id: 'u2', time: base + 31 }));
  assert.equal(turnResets.length, 2, 'queued next-turn messages do not reset the running turn');
  view = mirror.getView();
  assert.equal(view.turn, 1);
  assert.equal(getAllPages(mirror)[0][0].text, 'fallback prompt');

  mirror.handleSessionEvent(agent.session, event('turn/start', { turn: 2 }, 6, base + 100));
  view = mirror.getView();
  assert.equal(view.turn, 2);
  assert.equal(turnResets.length, 3);
  assert.deepEqual(getAllPages(mirror)[0], [{ kind: 'text', role: 'user', text: 'next turn prompt' }]);
  assert.deepEqual(view.steps, []);
});

test('UI focus remains authoritative and stale turn events cannot repaint the current turn', () => {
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
  assert.deepEqual(before, ['s2']);

  mirror.handleSessionEvent(first.session, userEvent(1, 'background prompt'));
  assert.equal(mirror.getCurrentId(), 's2');

  mirror.handleSessionEvent(second.session, event('turn/start', { turn: 1 }, 2, Date.now()));
  mirror.handleSessionEvent(second.session, userEvent(3, 'background seeded prompt', { id: 'u1' }));
  mirror.handleSessionEvent(second.session, event('turn/start', { turn: 2 }, 4, Date.now() + 1));
  mirror.handleSessionEvent(second.session, event('step/start', { turn: 2, step: 1 }, 5, Date.now() + 2));
  mirror.handleSessionEvent(second.session, event('turn/start', { turn: 3 }, 6, Date.now() + 3));
  mirror.handleSessionEvent(second.session, event('step/start', { turn: 3, step: 1 }, 7, Date.now() + 4));
  mirror.handleSessionEvent(second.session, event('step/start', { turn: 2, step: 2 }, 8, Date.now() + 5));
  mirror.handleSessionEvent(second.session, toolCallEvent(2, 2, 9, Date.now() + 6, 'stale-call', 'pwsh'));
  mirror.handleSessionEvent(second.session, event('turn/end', {
    turn: 2,
    reason: { kind: 'completed' },
  }, 10, Date.now() + 7));

  const view = mirror.getView();
  assert.equal(view.turn, 3);
  assert.deepEqual(view.steps.map((step) => step.id), ['think:3:1']);
  assert.equal(view.finalAnswer, null);
  assert.equal(mirror.getApprovalContext('s2', 'stale-call', 'pwsh').reason, 'tool_call_not_found');
  assert.ok(resets.length >= 2);
});

test('a tool call with oversized arguments is not offered for device approval', () => {
  const mirror = new SessionMirror();
  const agent = makeAgent('s1');
  mirror.seedAgents([agent]);
  mirror.handleSessionEvent(agent.session, toolCallEvent(1, 1, 1, Date.now(), 'big', 'write', {
    path: 'x.txt',
    content: 'a'.repeat(3000),
  }));
  const context = mirror.getApprovalContext('s1', 'big', 'write');
  assert.equal(context.ok, false);
  assert.equal(context.reason, 'tool_context_incomplete');
});

test('successful edit and write results publish line counts, while failed edits do not', () => {
  const ops = [];
  const mirror = new SessionMirror({ hooks: { onOps: (value) => ops.push(...value) } });
  const agent = makeAgent('s1');
  mirror.seedAgents([agent]);
  const base = Date.now();
  mirror.handleSessionEvent(agent.session, event('turn/start', { turn: 1 }, 1, base));

  mirror.handleSessionEvent(agent.session, toolCallEvent(1, 1, 2, base + 10, 'edit-1', 'edit', {
    file_path: 'src/a.js',
    old_string: 'SECRET_OLD',
    new_string: 'SECRET_OLD\nSECRET_NEW',
  }));
  let view = mirror.getView();
  assert.equal(view.steps.find((step) => step.id === 'tool:edit-1').diff, undefined);

  mirror.handleSessionEvent(agent.session, toolResultEvent(1, 1, 3, base + 1_010, 'edit-1', {
    meta: {
      diffs: [
        { path: 'src/a.js', oldText: 'SECRET_OLD', newText: 'SECRET_OLD\nSECRET_NEW' },
        { path: 'src/a.js', oldText: 'x\ny\nz', newText: 'x\nq\nz' },
      ],
    },
  }));
  view = mirror.getView();
  const edit = view.steps.find((step) => step.id === 'tool:edit-1');
  assert.equal(edit.state, 'done');
  assert.deepEqual(edit.diff, { added: 2, removed: 1 });
  const editPage = getAllPages(mirror).flat().find((item) => item.id === 'tool:edit-1');
  assert.deepEqual(editPage.diff, { added: 2, removed: 1 });
  assert.ok(ops.some((op) => op.op === 'upsert_step'
    && op.step.id === 'tool:edit-1'
    && op.step.diff?.added === 2
    && op.step.diff?.removed === 1));

  mirror.handleSessionEvent(agent.session, toolCallEvent(1, 1, 4, base + 1_100, 'write-1', 'write', {
    file_path: 'notes.txt',
    content: 'write-one\nwrite-two\n',
  }));
  mirror.handleSessionEvent(agent.session, toolResultEvent(1, 1, 5, base + 2_000, 'write-1', {
    // Current DSH reports an explicit create with no hunk metadata. The bridge
    // must derive the added line count from the requested content instead.
    meta: { operation: 'create', path: 'notes.txt', diffs: [] },
  }));
  view = mirror.getView();
  const write = view.steps.find((step) => step.id === 'tool:write-1');
  assert.equal(write.label, '写入文件');
  assert.deepEqual(write.diff, { added: 2, removed: 0 });

  mirror.handleSessionEvent(agent.session, toolCallEvent(1, 1, 6, base + 2_100, 'write-update', 'write', {
    file_path: 'notes.txt',
    content: 'write-one\nwrite-two-changed\n',
  }));
  mirror.handleSessionEvent(agent.session, toolResultEvent(1, 1, 7, base + 3_000, 'write-update', {
    meta: {
      operation: 'update',
      path: 'notes.txt',
      diffs: [{ path: 'notes.txt', oldText: 'write-one\nwrite-two', newText: 'write-one\nwrite-two-changed' }],
    },
  }));
  view = mirror.getView();
  const writeUpdate = view.steps.find((step) => step.id === 'tool:write-update');
  assert.deepEqual(writeUpdate.diff, { added: 1, removed: 1 });

  mirror.handleSessionEvent(agent.session, toolCallEvent(1, 1, 8, base + 3_100, 'edit-fail', 'edit', {
    file_path: 'src/a.js',
  }));
  mirror.handleSessionEvent(agent.session, toolResultEvent(1, 1, 9, base + 4_000, 'edit-fail', {
    isError: true,
    meta: { diffs: [{ path: 'src/a.js', oldText: 'before', newText: 'after' }] },
  }));
  view = mirror.getView();
  const failed = view.steps.find((step) => step.id === 'tool:edit-fail');
  assert.equal(failed.state, 'failed');
  assert.equal(failed.diff, undefined);
  assert.deepEqual(view.steps.map((step) => step.diff).filter(Boolean), [
    { added: 2, removed: 1 },
    { added: 2, removed: 0 },
    { added: 1, removed: 1 },
  ]);

  const serialized = JSON.stringify({ ops, pages: getAllPages(mirror) });
  assert.equal(serialized.includes('SECRET_OLD'), false);
  assert.equal(serialized.includes('SECRET_NEW'), false);
  assert.equal(serialized.includes('write-one'), false);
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
