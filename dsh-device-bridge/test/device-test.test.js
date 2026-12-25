import test from 'node:test';
import assert from 'node:assert/strict';
import { SessionMirror } from '../lib/session-mirror.js';
import {
  DEVICE_TEST_SESSION_TITLE,
  buildDeviceTestFinalAnswer,
  runDeviceTestSequence,
} from '../lib/device-test.js';

function makeAgent(id = 'device-test-session') {
  return {
    id,
    status: 'running',
    session: {
      id,
      seq: 0,
      title: DEVICE_TEST_SESSION_TITLE,
      header: { cwd: '/device-test' },
    },
    cancel() {},
  };
}

function allPages(mirror) {
  const view = mirror.getView();
  const pages = [];
  for (let page = 0; page < view.pageCount; page += 1) {
    const result = mirror.getCurrentPage({ binding: view.binding, turn: view.turn, page });
    assert.equal(result.ok, true);
    pages.push(...result.items);
  }
  return pages;
}

async function runSimulation(overrides = {}) {
  const agent = makeAgent();
  const mirror = new SessionMirror({ log: { warn() {} } });
  mirror.seedAgents([agent]);
  let sequence = 0;
  const phases = [];
  const calls = { approval: null, question: null };
  const answers = [
    { id: 'device_test_single', selected: ['继续测试'] },
    { id: 'device_test_multi', selected: ['行数统计', '分页滚动'] },
  ];
  const controller = new AbortController();
  const result = await runDeviceTestSequence({
    emit(type, data) {
      sequence += 1;
      mirror.handleSessionEvent(agent.session, { type, seq: sequence, time: Date.now(), data });
    },
    setPhase(phase) {
      phases.push(phase);
    },
    requestApproval(spec) {
      calls.approval = spec;
      return Promise.resolve('allowed-once');
    },
    requestQuestion(spec) {
      calls.question = spec;
      return Promise.resolve({ answers });
    },
    signal: controller.signal,
    delayScale: 0,
    questionSupported: true,
    ...overrides,
  });
  return { agent, mirror, phases, calls, result, answers };
}

test('the simulated turn covers prompts, step states, line counts, interactive prompts and paged answers', async () => {
  const { mirror, phases, calls, result, answers } = await runSimulation();
  const view = mirror.getView();
  assert.equal(view.session.title, DEVICE_TEST_SESSION_TITLE);
  assert.equal(view.turn, 1);
  assert.ok(view.steps.length >= 45);
  assert.ok(view.pageCount >= 3, `expected multiple pages, got ${view.pageCount}`);

  const promptItem = allPages(mirror).find((item) => item.kind === 'text' && item.role === 'user');
  assert.ok(promptItem);
  assert.match(promptItem.text, /测试按键/);
  assert.match(promptItem.text, /不会消耗 token/);
  assert.match(promptItem.text, /用户消息分隔/);
  assert.equal(promptItem.text.includes('\n\n'), true);

  const labels = new Set(view.steps.map((step) => step.label));
  for (const label of ['思考', '运行命令', '读取文件', '修改文件', '写入文件', '询问用户']) {
    assert.ok(labels.has(label), `missing ${label}`);
  }
  assert.ok(view.steps.some((step) => step.state === 'failed'));
  assert.ok(view.steps.some((step) => step.state === 'cancelled'));
  const edits = view.steps.filter((step) => step.label === '修改文件' && step.diff);
  const writes = view.steps.filter((step) => step.label === '写入文件' && step.diff);
  assert.ok(edits.some((step) => step.diff.added === 2 && step.diff.removed === 1));
  assert.ok(writes.some((step) => step.diff.added === 3 && step.diff.removed === 0));
  assert.equal(view.steps.find((step) => step.id === 'tool:device-test-write-failed').diff, undefined);
  assert.equal(view.steps.find((step) => step.id === 'tool:device-test-command').detail, '设备测试：演示命令摘要行与成功状态');

  assert.equal(calls.approval.callId, 'device-test-approval');
  assert.equal(calls.question.questions.length, 2);
  assert.ok(calls.question.questions.every((question) => question.options.length >= 2));
  assert.equal(calls.question.questions[1].multiSelect, true);
  assert.ok(phases.includes('approval'));
  assert.ok(phases.includes('question'));

  assert.equal(result.approvalOutcome, 'allowed-once');
  assert.deepEqual(result.answers, answers);
  assert.match(view.finalAnswer.text, /权限审批结果：允许本次/);
  assert.match(view.finalAnswer.text, /选项问答：由设备端回传/);
  assert.match(view.finalAnswer.text, /行数统计/);
  assert.match(view.finalAnswer.text, /分页测试 20\/20/);
  assert.ok(Buffer.byteLength(view.finalAnswer.text, 'utf8') > 8 * 1024);

  const updatedWrite = allPages(mirror).find((item) => item.kind === 'step' && item.id === 'tool:device-test-write');
  assert.deepEqual(updatedWrite.diff, { added: 3, removed: 0 });
});

test('unsupported option questions still complete the test summary without entering the question phase', async () => {
  const { mirror, phases, result } = await runSimulation({
    questionSupported: false,
    requestQuestion() {
      return Promise.resolve({
        answers: [
          { id: 'device_test_single', selected: ['继续测试'] },
          { id: 'device_test_multi', selected: [] },
        ],
      });
    },
  });
  assert.equal(phases.includes('question'), false);
  assert.match(mirror.getView().finalAnswer.text, /设备未声明 user-question-options，本轮走桌面回退/);
  assert.equal(mirror.getView().steps.find((step) => step.id === 'tool:device-test-question').state, 'done');
  assert.equal(result.answers[1].selected.length, 0);
});

test('the final-answer builder includes interaction results and enough pagination text', () => {
  const text = buildDeviceTestFinalAnswer({
    approvalOutcome: 'rejected',
    questionAnswers: [
      { id: 'q1', selected: ['A'] },
      { id: 'q2', selected: [] },
    ],
    questionSupported: false,
    fillerSteps: 12,
  });
  assert.match(text, /权限审批结果：拒绝/);
  assert.match(text, /问题 1：A/);
  assert.match(text, /问题 2：跳过/);
  assert.match(text, /分页用额外步骤：12 个/);
  assert.ok(text.includes('【分页测试 20/20】'));
  assert.ok(Buffer.byteLength(text, 'utf8') > 8 * 1024);
});
