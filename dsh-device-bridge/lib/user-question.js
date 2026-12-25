import { sanitizeText } from './text.js';

/**
 * Optional protocol-v5 extension for answering ordinary option-based
 * `ask_user_question` requests on the device.
 *
 * The device advertises this feature in its pair_result/auth_result; without
 * the advertisement the Host leaves all questions on DSH's desktop answerer.
 * Only labels are accepted back from the device: there is deliberately no
 * free-text/custom input in this remote path.
 */

export const USER_QUESTION_OPTIONS_FEATURE = 'user-question-options';

export const USER_QUESTION_MAX_QUESTIONS = 8;
export const USER_QUESTION_MAX_OPTIONS_PER_QUESTION = 16;
export const USER_QUESTION_PROMPT_MAX_BYTES = 6000;
export const USER_QUESTION_ID_MAX_BYTES = 96;
export const USER_QUESTION_HEADER_MAX_BYTES = 160;
export const USER_QUESTION_TEXT_MAX_BYTES = 1000;
export const USER_QUESTION_DETAIL_MAX_BYTES = 2000;
export const USER_QUESTION_OPTION_LABEL_MAX_BYTES = 240;
export const USER_QUESTION_OPTION_DESCRIPTION_MAX_BYTES = 600;

function boundedSanitized(value, maxBytes, { singleLine = false } = {}) {
  let text = sanitizeText(typeof value === 'string' ? value : '');
  if (singleLine) text = text.replace(/\s+/g, ' ').trim();
  if (!text) return { ok: false };
  if (Buffer.byteLength(text, 'utf8') > maxBytes) return { ok: false };
  return { ok: true, text };
}

function validId(value) {
  return typeof value === 'string'
    && value.length > 0
    && Buffer.byteLength(value, 'utf8') <= USER_QUESTION_ID_MAX_BYTES
    && !/[\u0000-\u001f\u007f]/.test(value);
}

/**
 * Normalize one DSH user-question request's questions into the device prompt
 * payload, or decline so the request stays on the desktop answerer.
 *
 * @param {unknown} questions - DSH AskUserQuestionItem[].
 * @param {{ id?: string }} [options]
 * @returns {{ ok: true, prompt: object } | { ok: false, reason: string }}
 */
export function prepareUserQuestionPrompt(questions, { id } = {}) {
  if (!Array.isArray(questions) || questions.length === 0) return { ok: false, reason: 'no_questions' };
  if (questions.length > USER_QUESTION_MAX_QUESTIONS) return { ok: false, reason: 'too_many_questions' };
  if (!validId(id)) return { ok: false, reason: 'invalid_prompt_id' };

  const questionIds = new Set();
  const normalized = [];
  for (const question of questions) {
    if (!question || typeof question !== 'object' || Array.isArray(question)) {
      return { ok: false, reason: 'invalid_question' };
    }
    if (question.intent !== undefined) return { ok: false, reason: 'special_intent' };
    if (!validId(question.id) || questionIds.has(question.id)) return { ok: false, reason: 'invalid_question_id' };
    questionIds.add(question.id);

    const text = boundedSanitized(question.question, USER_QUESTION_TEXT_MAX_BYTES);
    if (!text.ok) return { ok: false, reason: 'invalid_question_text' };

    let header;
    if (question.header !== undefined) {
      const raw = sanitizeText(typeof question.header === 'string' ? question.header : '').replace(/\s+/g, ' ').trim();
      if (raw) {
        const checked = boundedSanitized(raw, USER_QUESTION_HEADER_MAX_BYTES, { singleLine: true });
        if (!checked.ok) return { ok: false, reason: 'invalid_header' };
        header = checked.text;
      }
    }

    let detail;
    if (question.detail !== undefined) {
      const raw = sanitizeText(typeof question.detail === 'string' ? question.detail : '');
      if (raw) {
        const checked = boundedSanitized(raw, USER_QUESTION_DETAIL_MAX_BYTES);
        if (!checked.ok) return { ok: false, reason: 'invalid_detail' };
        detail = checked.text;
      }
    }

    if (!Array.isArray(question.options) || question.options.length === 0) {
      return { ok: false, reason: 'missing_options' };
    }
    if (question.options.length > USER_QUESTION_MAX_OPTIONS_PER_QUESTION) {
      return { ok: false, reason: 'too_many_options' };
    }
    const options = [];
    const optionLabels = new Set();
    for (const option of question.options) {
      if (!option || typeof option !== 'object' || Array.isArray(option)) {
        return { ok: false, reason: 'invalid_option' };
      }
      const label = boundedSanitized(option.label, USER_QUESTION_OPTION_LABEL_MAX_BYTES, { singleLine: true });
      if (!label.ok) return { ok: false, reason: 'invalid_option_label' };
      // The remote answer identifies choices by label, so a duplicate label
      // would make a selection ambiguous. Leave such a request on the desktop.
      if (optionLabels.has(label.text)) return { ok: false, reason: 'duplicate_option_label' };
      optionLabels.add(label.text);
      let description;
      if (option.description !== undefined) {
        const raw = sanitizeText(typeof option.description === 'string' ? option.description : '');
        if (raw) {
          const checked = boundedSanitized(raw, USER_QUESTION_OPTION_DESCRIPTION_MAX_BYTES);
          if (!checked.ok) return { ok: false, reason: 'invalid_option_description' };
          description = checked.text;
        }
      }
      options.push({
        label: label.text,
        ...(description !== undefined ? { description } : {}),
      });
    }

    normalized.push({
      id: question.id,
      ...(header !== undefined ? { header } : {}),
      question: text.text,
      ...(detail !== undefined ? { detail } : {}),
      multiSelect: question.multiSelect === true,
      options,
    });
  }

  const prompt = { id, questions: normalized };
  if (Buffer.byteLength(JSON.stringify(prompt), 'utf8') > USER_QUESTION_PROMPT_MAX_BYTES) {
    return { ok: false, reason: 'prompt_too_large' };
  }
  return { ok: true, prompt };
}

/**
 * Validate a `question_answer` frame from the device against the prompt that
 * is currently displayed. Empty `selected` is DSH's explicit skip marker for
 * that question; there is no custom/free-text answer in this path.
 *
 * @param {object} prompt - Normalized device prompt.
 * @param {unknown} answers - Device's answer items.
 * @returns {{ ok: true, answers: {id: string, selected: string[]}[] } | { ok: false, reason: string }}
 */
export function validateUserQuestionAnswers(prompt, answers) {
  const questions = Array.isArray(prompt?.questions) ? prompt.questions : null;
  if (!questions || questions.length === 0) return { ok: false, reason: 'no_active_prompt' };
  if (!Array.isArray(answers) || answers.length !== questions.length) {
    return { ok: false, reason: 'answer_count_mismatch' };
  }

  const expected = new Map(questions.map((question) => [question.id, question]));
  const byQuestion = new Map();
  for (const answer of answers) {
    if (!answer || typeof answer !== 'object' || Array.isArray(answer)) {
      return { ok: false, reason: 'invalid_answer' };
    }
    if (Object.prototype.hasOwnProperty.call(answer, 'custom')) {
      return { ok: false, reason: 'custom_answer_unsupported' };
    }
    if (typeof answer.id !== 'string' || !expected.has(answer.id) || byQuestion.has(answer.id)) {
      return { ok: false, reason: 'invalid_answer_id' };
    }
    if (!Array.isArray(answer.selected) || answer.selected.some((label) => typeof label !== 'string')) {
      return { ok: false, reason: 'invalid_selection' };
    }
    const labels = new Set(answer.selected);
    if (labels.size !== answer.selected.length) return { ok: false, reason: 'duplicate_selection' };
    const question = expected.get(answer.id);
    if (question.multiSelect !== true && answer.selected.length > 1) {
      return { ok: false, reason: 'single_select_overflow' };
    }
    const offered = new Set(question.options.map((option) => option.label));
    if (answer.selected.some((label) => !offered.has(label))) {
      return { ok: false, reason: 'unknown_selection' };
    }
    byQuestion.set(answer.id, labels);
  }

  // Return the batch in prompt order and option order, matching the normal DSH
  // answer shape. Each question always contributes one item, including skips.
  return {
    ok: true,
    answers: questions.map((question) => ({
      id: question.id,
      selected: question.options
        .map((option) => option.label)
        .filter((label) => byQuestion.get(question.id).has(label)),
    })),
  };
}
