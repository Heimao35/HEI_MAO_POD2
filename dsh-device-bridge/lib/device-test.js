/**
 * Plugin-side simulated turn for exercising the device UI without a real DSH
 * conversation. Every event below is an ordinary synthetic DSH session event;
 * the normal SessionMirror, page builder, approval broker and user-question
 * broker produce the device frames. The device protocol is unchanged.
 */

export const DEVICE_TEST_SESSION_TITLE = '设备测试（模拟一轮）';
export const DEVICE_TEST_FILLER_STEPS = 40;
const FILLER_WAIT_PATTERN_MS = [500, 700, 600, 800];

const TURN = 1;
const APPROVAL_CALL_ID = 'device-test-approval';
const QUESTION_CALL_ID = 'device-test-question';
const APPROVAL_REASON = '设备测试：验证权限审批弹窗（不会执行真实命令）';

const USER_PROMPTS = [
  {
    id: 'device-test-prompt-1',
    text: '【设备测试】这是一轮由插件端“测试按键”生成的模拟会话，不调用真实模型，也不会消耗 token。',
  },
  {
    id: 'device-test-prompt-2',
    text: '请检查本轮内容：用户消息分隔、步骤状态与耗时、命令摘要、编辑/写入行数、权限审批、选项问答，以及步骤列表和最终回答分页。',
  },
];

const TEST_QUESTIONS = [
  {
    id: 'device_test_single',
    header: '设备测试',
    question: '请选择一个测试选项（单选）。',
    options: [
      { label: '继续测试', description: '只用于验证设备端的选项选择' },
      { label: '跳过本问', description: '提交空选择，验证跳过语义' },
    ],
    multiSelect: false,
  },
  {
    id: 'device_test_multi',
    header: '设备测试（多选）',
    question: '请选择要检查的设备显示项，可多选。',
    options: [
      { label: '步骤与耗时', description: '检查步骤列表和运行状态' },
      { label: '行数统计', description: '检查编辑/写入步骤的增删行数' },
      { label: '分页滚动', description: '检查步骤页和最终回答页的滚动加载' },
    ],
    multiSelect: true,
  },
];

const FILLER_TOOLS = [
  { name: 'read', arguments: { file_path: '/device-test/steps.md' } },
  { name: 'read_image', arguments: { path: '/device-test/preview.png' } },
  { name: 'grep', arguments: { pattern: 'device-test', path: '/device-test' } },
  { name: 'glob', arguments: { pattern: '**/*.md' } },
  { name: 'search', arguments: { query: 'DSH device bridge test' } },
  { name: 'todo_write', arguments: { todos: [] } },
];

const FINAL_PARAGRAPH = '分页测试内容：这一段用于验证最终回答在设备上的自动分页、文本块拼接和滚动加载能力，不代表真实对话内容。';

function cloneQuestions() {
  return TEST_QUESTIONS.map((question) => ({
    ...question,
    options: question.options.map((option) => ({ ...option })),
  }));
}

export function deviceTestAbortError(message = 'device test was stopped') {
  const error = new Error(message);
  error.name = 'AbortError';
  return error;
}

function abortableDelay(ms, signal) {
  if (signal.aborted) return Promise.reject(deviceTestAbortError());
  const delay = Number.isFinite(ms) ? Math.max(0, ms) : 0;
  if (delay === 0) return Promise.resolve();
  return new Promise((resolve, reject) => {
    let timer = null;
    const onAbort = () => {
      if (timer !== null) clearTimeout(timer);
      reject(deviceTestAbortError());
    };
    timer = setTimeout(() => {
      signal.removeEventListener('abort', onAbort);
      resolve();
    }, delay);
    signal.addEventListener('abort', onAbort, { once: true });
  });
}

function settle(promise) {
  return Promise.resolve(promise).then(
    (value) => ({ ok: true, value }),
    (error) => ({ ok: false, error }),
  );
}

function message(id, text) {
  return {
    id,
    role: 'user',
    source: { kind: 'user' },
    content: [{ type: 'text', text }],
  };
}

function toolResultMessage(callId, { isError = false, text = '' } = {}) {
  return {
    role: 'tool',
    toolCallId: callId,
    isError,
    content: [{ type: 'text', text }],
  };
}

function approvalLabel(outcome) {
  if (outcome === 'allowed-once') return '允许本次';
  if (outcome === 'rejected') return '拒绝';
  if (outcome === 'cancelled') return '已取消';
  return String(outcome ?? '未知');
}

function answerSummary(answers) {
  if (!Array.isArray(answers) || answers.length === 0) return '无答案数据';
  return answers.map((answer, index) => {
    const labels = Array.isArray(answer?.selected) && answer.selected.length > 0
      ? answer.selected.join('、')
      : '跳过';
    return `问题 ${index + 1}：${labels}`;
  }).join('；');
}

/**
 * Build a long final answer so the test exercises final-answer pagination.
 * The result includes the actual simulated interaction outcomes, making it
 * visible that the device's approval and option answers reached the plugin.
 */
export function buildDeviceTestFinalAnswer({
  approvalOutcome,
  questionAnswers,
  questionSupported,
  fillerSteps = DEVICE_TEST_FILLER_STEPS,
} = {}) {
  const lines = [
    '【设备测试】模拟会话完成。',
    '',
    '本轮内容由插件端“测试按键”生成，没有调用真实模型，也不消耗 token。',
    '',
    '覆盖项目：',
    '- 两条排队用户消息',
    '- 思考、运行命令、读取文件、修改文件和写入文件步骤',
    '- 完成、失败和取消的步骤状态',
    '- 命令摘要与编辑/写入行数',
    '- 权限审批弹窗',
    '- 设备选项问答弹窗（设备声明 user-question-options 时）',
    '- 步骤列表与长最终回答分页',
    '',
    `权限审批结果：${approvalLabel(approvalOutcome)}`,
    `选项问答：${questionSupported ? '由设备端回传' : '设备未声明 user-question-options，本轮走桌面回退'}`,
    `回答摘要：${answerSummary(questionAnswers)}`,
    `分页用额外步骤：${String(fillerSteps)} 个`,
    '',
    '下面是用于验证最终回答分页的长文本。',
    '',
  ];

  // About 20 paragraphs keeps the final answer on multiple pages while
  // remaining small enough for the device to scroll comfortably.
  for (let index = 1; index <= 20; index += 1) {
    lines.push(`【分页测试 ${index}/20】`);
    lines.push('');
    lines.push(`${FINAL_PARAGRAPH}${FINAL_PARAGRAPH}${FINAL_PARAGRAPH}`);
    lines.push('');
  }
  return lines.join('\n');
}

/**
 * Emit one complete simulated turn through the supplied activity hooks.
 *
 * The bridge supplies `emit`, `requestApproval`, `requestQuestion`, `setPhase`
 * and an abort signal. This function deliberately knows nothing about sockets,
 * page serving, tool execution, or DSH services.
 */
export async function runDeviceTestSequence({
  emit,
  requestApproval,
  requestQuestion,
  setPhase = () => {},
  signal,
  delayScale = 1,
  fillerSteps = DEVICE_TEST_FILLER_STEPS,
  questionSupported = false,
} = {}) {
  if (typeof emit !== 'function') throw new TypeError('emit is required');
  if (typeof requestApproval !== 'function') throw new TypeError('requestApproval is required');
  if (typeof requestQuestion !== 'function') throw new TypeError('requestQuestion is required');
  if (!signal) throw new TypeError('signal is required');

  const scale = Number.isFinite(delayScale) && delayScale >= 0 ? delayScale : 1;
  const steps = Number.isSafeInteger(fillerSteps) && fillerSteps >= 0
    ? fillerSteps
    : DEVICE_TEST_FILLER_STEPS;
  const delay = (ms) => abortableDelay(ms * scale, signal);
  const send = (type, data) => {
    if (signal.aborted) throw deviceTestAbortError();
    emit(type, data);
  };
  let stepNumber = 0;
  const nextStep = () => {
    stepNumber += 1;
    return stepNumber;
  };
  const tool = async ({
    callId,
    name,
    arguments: args,
    waitMs = 300,
    isError = false,
    resultText = '模拟结果',
    meta,
  }) => {
    const step = nextStep();
    send('tool/call', { turn: TURN, step, callId, name, arguments: args });
    await delay(waitMs);
    send('tool/result', {
      turn: TURN,
      step,
      ...(meta !== undefined ? { meta } : {}),
      message: toolResultMessage(callId, { isError, text: resultText }),
    });
  };

  send('agent/inbox/spliced', {
    target: 'next-turn',
    inserted: USER_PROMPTS.map((prompt) => message(prompt.id, prompt.text)),
  });
  send('turn/start', { turn: TURN });
  setPhase('running');

  // A normal model generation step.
  let step = nextStep();
  send('step/start', { turn: TURN, step });
  await delay(650);
  send('assistant/message', {
    turn: TURN,
    step,
    message: {
      role: 'assistant',
      content: [
        { type: 'reasoning', text: '设备测试：生成模拟会话步骤。' },
        { type: 'text', text: '正在准备设备测试步骤。' },
      ],
    },
  });

  // Command step with a human-readable description.
  await tool({
    callId: 'device-test-command',
    name: 'pwsh',
    arguments: {
      command: 'dsh-device-bridge --device-test',
      description: '设备测试：演示命令摘要行与成功状态',
      workdir: '/device-test',
    },
    waitMs: 650,
    resultText: '模拟命令已完成',
  });

  // Read step.
  await tool({
    callId: 'device-test-read',
    name: 'read',
    arguments: { file_path: '/device-test/notes.md' },
    waitMs: 300,
    resultText: '模拟读取内容',
  });

  // Edit step with applied diff context.
  await tool({
    callId: 'device-test-edit',
    name: 'edit',
    arguments: {
      file_path: '/device-test/notes.md',
      old_string: '第一行\n第二行\n第三行',
      new_string: '第一行\n第二行（已测试）\n第三行\n第四行',
    },
    waitMs: 400,
    resultText: '模拟修改已应用',
    meta: {
      path: '/device-test/notes.md',
      diffs: [{
        path: '/device-test/notes.md',
        oldText: '第一行\n第二行\n第三行',
        newText: '第一行\n第二行（已测试）\n第三行\n第四行',
      }],
    },
  });

  // Write-create step. Current DSH returns no diff hunks for create; the
  // bridge derives the added line count from the requested content.
  await tool({
    callId: 'device-test-write',
    name: 'write',
    arguments: {
      file_path: '/device-test/generated.txt',
      content: '设备测试写入第一行\n设备测试写入第二行\n设备测试写入第三行\n',
    },
    waitMs: 400,
    resultText: '模拟新建文件完成',
    meta: {
      operation: 'create',
      path: '/device-test/generated.txt',
      diffs: [],
    },
  });

  // A failed mutation must not publish line counts.
  await tool({
    callId: 'device-test-write-failed',
    name: 'edit',
    arguments: { file_path: '/device-test/blocked.txt' },
    waitMs: 350,
    isError: true,
    resultText: '模拟失败：该文件不可写',
    meta: {
      operation: 'create',
      path: '/device-test/blocked.txt',
      diffs: [],
    },
  });

  // A cancelled reasoning step.
  step = nextStep();
  send('step/start', { turn: TURN, step });
  await delay(280);
  send('step/end', { turn: TURN, step });

  // Approval and option-question steps are intentionally requested together.
  // They share the plugin's prompt queue: approval opens first, the question
  // waits behind it.
  const approvalStep = nextStep();
  send('tool/call', {
    turn: TURN,
    step: approvalStep,
    callId: APPROVAL_CALL_ID,
    name: 'pwsh',
    arguments: {
      command: 'dsh-device-bridge --device-test-approval',
      description: '设备测试：模拟权限审批（不会执行）',
      workdir: '/device-test',
    },
  });
  const questionStep = nextStep();
  const questions = cloneQuestions();
  send('tool/call', {
    turn: TURN,
    step: questionStep,
    callId: QUESTION_CALL_ID,
    name: 'ask_user_question',
    arguments: { questions },
  });

  setPhase('approval');
  const approvalPromise = Promise.resolve().then(() => requestApproval({
    callId: APPROVAL_CALL_ID,
    toolName: 'pwsh',
    reason: APPROVAL_REASON,
  }));
  const questionPromise = Promise.resolve().then(() => requestQuestion({
    waitCallId: QUESTION_CALL_ID,
    questions: cloneQuestions(),
  }));
  const approvalSettled = settle(approvalPromise);
  const questionSettled = settle(questionPromise);

  const approvalResult = await approvalSettled;
  if (signal.aborted) throw deviceTestAbortError();
  if (!approvalResult.ok) throw approvalResult.error;
  if (approvalResult.value === 'cancelled') throw deviceTestAbortError();
  const approvalOutcome = approvalResult.value;
  send('tool/result', {
    turn: TURN,
    step: approvalStep,
    message: toolResultMessage(APPROVAL_CALL_ID, {
      isError: approvalOutcome !== 'allowed-once',
      text: `模拟审批结果：${approvalOutcome}`,
    }),
  });

  if (questionSupported) setPhase('question');
  else setPhase('running');
  const questionResult = await questionSettled;
  if (signal.aborted) throw deviceTestAbortError();
  if (!questionResult.ok) throw questionResult.error;
  const answers = questionResult.value?.answers ?? [];
  send('tool/result', {
    turn: TURN,
    step: questionStep,
    message: toolResultMessage(QUESTION_CALL_ID, {
      isError: false,
      text: '模拟选项回答已收到',
    }),
  });
  setPhase('running');
  // The device can be busy closing its question dialog after submitting an
  // answer. Pause before generating the long filler run.
  await delay(500);

  // A shorter step run, presented at human-scale intervals, keeps the device
  // event rate close to a real model turn. Each step goes through the normal
  // update path just like a real tool call/result pair.
  for (let index = 0; index < steps; index += 1) {
    const template = FILLER_TOOLS[index % FILLER_TOOLS.length];
    const waitMs = FILLER_WAIT_PATTERN_MS[index % FILLER_WAIT_PATTERN_MS.length];
    await tool({
      callId: `device-test-filler-${index}`,
      name: template.name,
      arguments: template.arguments,
      waitMs,
      resultText: '模拟分页步骤完成',
    });
  }

  // Let the device settle before announcing final-answer pages, so its page
  // requests do not overlap with the last step of the simulated turn.
  await delay(500);

  // Final model generation step and normal final answer.
  const finalAnswer = buildDeviceTestFinalAnswer({
    approvalOutcome,
    questionAnswers: answers,
    questionSupported,
    fillerSteps: steps,
  });
  step = nextStep();
  send('step/start', { turn: TURN, step });
  await delay(400);
  send('assistant/message', {
    turn: TURN,
    step,
    message: {
      role: 'assistant',
      content: [{ type: 'text', text: finalAnswer }],
    },
  });
  send('step/end', { turn: TURN, step });
  send('turn/end', { turn: TURN, reason: { kind: 'completed' } });
  return { finalAnswer, approvalOutcome, answers };
}
