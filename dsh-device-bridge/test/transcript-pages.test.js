import test from 'node:test';
import assert from 'node:assert/strict';
import {
  PAGE_MAX_STEPS,
  PAGE_MAX_TEXT_BYTES,
  buildTranscriptPages,
  splitTextIntoChunks,
} from '../lib/transcript-pages.js';

function makeStep(index, extra = {}) {
  return {
    id: `tool:${index}`,
    label: '运行命令',
    state: 'done',
    durationMs: 100,
    ...extra,
  };
}

function pageTextBytes(page) {
  let total = 0;
  for (const item of page) {
    if (item.kind === 'text') total += Buffer.byteLength(item.text, 'utf8');
    else if (item.kind === 'step' && item.detail) total += Buffer.byteLength(item.detail, 'utf8');
  }
  return total;
}

test('text chunking preserves every character and respects UTF-8 boundaries', () => {
  const text = `第一段\r\n\r\n\r\n第二段 ${'😀'.repeat(20)} 结尾`;
  const normalized = '第一段\n\n第二段 ' + '😀'.repeat(20) + ' 结尾';
  const chunks = splitTextIntoChunks(text, 13);
  assert.equal(chunks.join(''), normalized);
  for (const chunk of chunks) {
    assert.ok(Buffer.byteLength(chunk, 'utf8') <= 13);
    assert.equal(chunk.includes('\uFFFD'), false);
  }
  assert.deepEqual(splitTextIntoChunks(' \n\r\n '), []);
});

test('a prompt, all steps and the final answer are split into bounded pages', () => {
  const prompt = `请处理这个任务\n${'长提示词'.repeat(800)}`;
  const steps = Array.from({ length: PAGE_MAX_STEPS + 2 }, (_, index) => makeStep(index));
  const answer = `最终回答\n${'答案内容'.repeat(1000)}`;
  const { pages, stepPages } = buildTranscriptPages({
    prompts: [prompt],
    steps,
    finalAnswer: answer,
  });

  assert.ok(pages.length >= 4);
  assert.ok(pages.every((page) => page.length > 0));
  assert.ok(pages.every((page) => page.filter((item) => item.kind === 'step').length <= PAGE_MAX_STEPS));
  assert.ok(pages.every((page) => pageTextBytes(page) <= PAGE_MAX_TEXT_BYTES));

  const items = pages.flat();
  const userText = items.filter((item) => item.kind === 'text' && item.role === 'user')
    .map((item) => item.text)
    .join('');
  const answerText = items.filter((item) => item.kind === 'text' && item.role === 'answer')
    .map((item) => item.text)
    .join('');
  assert.equal(userText, prompt.replace(/\r\n?/g, '\n'));
  assert.equal(answerText, answer);

  const stepItems = items.filter((item) => item.kind === 'step');
  assert.equal(stepItems.length, steps.length);
  assert.equal(stepItems[0].page, stepPages.get(stepItems[0].id));
  assert.equal(stepPages.get(`tool:${PAGE_MAX_STEPS}`), stepItems[PAGE_MAX_STEPS].page);
  assert.notEqual(stepItems[PAGE_MAX_STEPS - 1].page, stepItems[PAGE_MAX_STEPS].page);

  // A final answer always begins on a fresh page after the step pages.
  const firstAnswerPage = pages.findIndex((page) => page.some((item) => item.kind === 'text' && item.role === 'answer'));
  const lastStepPage = pages.reduce((last, page, index) => (
    page.some((item) => item.kind === 'step') ? index : last
  ), -1);
  assert.ok(firstAnswerPage > lastStepPage);
  assert.ok(pages.slice(0, firstAnswerPage).every((page) => page.every((item) => item.kind === 'step' || item.role === 'user')));
  assert.ok(pages.slice(firstAnswerPage).every((page) => page.every((item) => item.kind === 'text' && item.role === 'answer')));
});

test('command detail bytes count toward each page text budget', () => {
  const detail = '描述'.repeat(100); // 600 UTF-8 bytes, before the caller's 200-byte cap
  const steps = Array.from({ length: 40 }, (_, index) => makeStep(index, { detail }));
  const { pages } = buildTranscriptPages({ steps });
  assert.ok(pages.length > 1);
  for (const page of pages) assert.ok(pageTextBytes(page) <= PAGE_MAX_TEXT_BYTES);
  assert.equal(pages.flat().filter((item) => item.kind === 'step').length, steps.length);
});

test('multiple queued user messages stay readable and in order', () => {
  const { pages } = buildTranscriptPages({ prompts: ['first message', 'second message'] });
  const text = pages.flat().filter((item) => item.kind === 'text' && item.role === 'user')
    .map((item) => item.text)
    .join('');
  assert.equal(text, 'first message\n\nsecond message');
});

test('an empty turn produces no pages', () => {
  assert.deepEqual(buildTranscriptPages(), { pages: [], stepPages: new Map() });
  assert.deepEqual(buildTranscriptPages({ prompts: ['  \n '], steps: [], finalAnswer: ' ' }), { pages: [], stepPages: new Map() });
});
