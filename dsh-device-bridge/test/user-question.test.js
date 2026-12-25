import test from 'node:test';
import assert from 'node:assert/strict';
import {
  USER_QUESTION_OPTIONS_FEATURE,
  prepareUserQuestionPrompt,
  validateUserQuestionAnswers,
} from '../lib/user-question.js';

function baseQuestions() {
  return [
    {
      id: 'q1',
      header: '  Choose   Mode ',
      question: ' Which path? ',
      detail: 'Both paths are safe.\nChoose one.',
      options: [
        { label: ' Fast\nmode ', description: 'Quick path' },
        { label: 'Safe' },
      ],
    },
    {
      id: 'q2',
      question: 'Which checks?',
      multiSelect: true,
      options: [
        { label: ' Lint ' },
        { label: 'Test' },
      ],
    },
  ];
}

test('an ordinary option question batch is normalized into one device prompt', () => {
  const result = prepareUserQuestionPrompt(baseQuestions(), { id: 'uq_test' });
  assert.equal(result.ok, true);
  assert.deepEqual(result.prompt, {
    id: 'uq_test',
    questions: [
      {
        id: 'q1',
        header: 'Choose Mode',
        question: 'Which path?',
        detail: 'Both paths are safe.\nChoose one.',
        multiSelect: false,
        options: [
          { label: 'Fast mode', description: 'Quick path' },
          { label: 'Safe' },
        ],
      },
      {
        id: 'q2',
        question: 'Which checks?',
        multiSelect: true,
        options: [{ label: 'Lint' }, { label: 'Test' }],
      },
    ],
  });
  assert.equal(JSON.stringify(result.prompt).includes('custom'), false);
  assert.equal(USER_QUESTION_OPTIONS_FEATURE, 'user-question-options');
});

test('ineligible questions are declined so DSH can keep them on the desktop', () => {
  assert.equal(prepareUserQuestionPrompt([], { id: 'p' }).reason, 'no_questions');
  assert.equal(prepareUserQuestionPrompt([{ id: 'q', question: 'Q' }], { id: 'p' }).reason, 'missing_options');
  assert.equal(prepareUserQuestionPrompt([{
    id: 'q',
    question: 'Q',
    intent: { kind: 'plan-review', approve: 'Approve' },
    options: [{ label: 'Approve' }],
  }], { id: 'p' }).reason, 'special_intent');
  assert.equal(prepareUserQuestionPrompt([{
    id: 'q',
    question: 'Q',
    options: [{ label: 'A' }, { label: ' A ' }],
  }], { id: 'p' }).reason, 'duplicate_option_label');
  assert.equal(prepareUserQuestionPrompt([{
    id: 'q',
    question: 'Q',
    options: [{ label: 'A', description: 'x'.repeat(700) }],
  }], { id: 'p' }).reason, 'invalid_option_description');
  assert.equal(prepareUserQuestionPrompt(baseQuestions(), {}).reason, 'invalid_prompt_id');

  const tooMany = Array.from({ length: 9 }, (_, index) => ({
    id: `q${index}`,
    question: 'Q',
    options: [{ label: 'A' }],
  }));
  assert.equal(prepareUserQuestionPrompt(tooMany, { id: 'p' }).reason, 'too_many_questions');

  const tooManyOptions = Array.from({ length: 17 }, (_, index) => ({ label: `Option ${index}` }));
  assert.equal(prepareUserQuestionPrompt([{
    id: 'q',
    question: 'Q',
    options: tooManyOptions,
  }], { id: 'p' }).reason, 'too_many_options');

  const tooLarge = Array.from({ length: 16 }, (_, index) => ({
    label: `Option ${index}`,
    description: 'x'.repeat(550),
  }));
  assert.equal(prepareUserQuestionPrompt([{
    id: 'q',
    question: 'Q',
    options: tooLarge,
  }], { id: 'p' }).reason, 'prompt_too_large');
});

test('selected option labels are validated and returned in prompt and option order', () => {
  const prepared = prepareUserQuestionPrompt(baseQuestions(), { id: 'p' });
  assert.equal(prepared.ok, true);
  const valid = validateUserQuestionAnswers(prepared.prompt, [
    { id: 'q2', selected: ['Test', 'Lint'] },
    { id: 'q1', selected: ['Safe'] },
  ]);
  assert.deepEqual(valid, {
    ok: true,
    answers: [
      { id: 'q1', selected: ['Safe'] },
      { id: 'q2', selected: ['Lint', 'Test'] },
    ],
  });

  const skipped = validateUserQuestionAnswers(prepared.prompt, [
    { id: 'q1', selected: [] },
    { id: 'q2', selected: [] },
  ]);
  assert.equal(skipped.ok, true);
  assert.deepEqual(skipped.answers, [
    { id: 'q1', selected: [] },
    { id: 'q2', selected: [] },
  ]);
});

test('invalid option answers are rejected without inventing a custom answer', () => {
  const prepared = prepareUserQuestionPrompt(baseQuestions(), { id: 'p' });
  const prompt = prepared.prompt;
  const badBatches = [
    [[{ id: 'q1', selected: ['Safe'] }], 'answer_count_mismatch'],
    [[{ id: 'q1', selected: ['Safe'] }, { id: 'q1', selected: ['Safe'] }], 'invalid_answer_id'],
    [[{ id: 'q1', selected: ['Safe'] }, { id: 'unknown', selected: [] }], 'invalid_answer_id'],
    [[{ id: 'q1', selected: ['Safe'], custom: 'typed' }, { id: 'q2', selected: [] }], 'custom_answer_unsupported'],
    [[{ id: 'q1', selected: 'Safe' }, { id: 'q2', selected: [] }], 'invalid_selection'],
    [[{ id: 'q1', selected: ['Safe', 'Safe'] }, { id: 'q2', selected: [] }], 'duplicate_selection'],
    [[{ id: 'q1', selected: ['Fast mode', 'Safe'] }, { id: 'q2', selected: [] }], 'single_select_overflow'],
    [[{ id: 'q1', selected: ['Not offered'] }, { id: 'q2', selected: [] }], 'unknown_selection'],
    [[{ id: 'q1', selected: ['Safe'] }, { id: 'q2', selected: ['Unknown'] }], 'unknown_selection'],
  ];
  for (const [answers, reason] of badBatches) {
    assert.deepEqual(validateUserQuestionAnswers(prompt, answers), { ok: false, reason }, reason);
  }
  assert.equal(validateUserQuestionAnswers(null, []).reason, 'no_active_prompt');
});
