import { sanitizeText } from './text.js';

/**
 * Paged current-turn transcript construction for protocol v5.
 *
 * The PC keeps the complete current turn. The device only retains two pages at
 * a time, so every page is bounded independently of total turn length:
 *   - at most PAGE_MAX_STEPS step items;
 *   - at most PAGE_MAX_ITEMS total items (steps + text fragments), bounding the
 *     device's per-item metadata overhead;
 *   - at most PAGE_MAX_TEXT_BYTES of text (prompt/final-answer chunks plus
 *     command-summary detail text).
 *
 * Pages are built from the start of the turn. Appending steps or the final
 * answer never changes an existing page's contents except when the final answer
 * is appended. A final answer always starts on a fresh page, so step pages stay
 * immutable; this makes page-index-based history requests stable.
 */

export const PAGE_MAX_STEPS = 128;
export const PAGE_MAX_ITEMS = 160;
export const PAGE_MAX_TEXT_BYTES = 8 * 1024;
export const TEXT_ITEM_MAX_BYTES = 1024;
export const STEP_DETAIL_MAX_BYTES = 200;

/**
 * Split one prompt or final-answer text into strings no larger than maxBytes.
 *
 * Text is preserved exactly after sanitizeText(): no character is dropped and
 * code-point boundaries are respected. Chunk boundaries prefer an existing
 * newline when one fits; long single lines are split at a code-point boundary.
 */
export function splitTextIntoChunks(value, maxBytes = TEXT_ITEM_MAX_BYTES) {
  return splitRawTextIntoChunks(sanitizeText(String(value ?? '')), maxBytes);
}

function splitRawTextIntoChunks(text, maxBytes = TEXT_ITEM_MAX_BYTES) {
  if (!text) return [];
  if (!Number.isFinite(maxBytes) || maxBytes < 1) return [text];
  if (Buffer.byteLength(text, 'utf8') <= maxBytes) return [text];

  const chunks = [];
  let current = '';
  let currentBytes = 0;
  let lastNewline = -1;

  const flushBeforeOversize = () => {
    if (lastNewline > 0) {
      chunks.push(current.slice(0, lastNewline));
      current = current.slice(lastNewline);
      currentBytes = Buffer.byteLength(current, 'utf8');
      const index = current.lastIndexOf('\n');
      lastNewline = index >= 0 ? index + 1 : -1;
      return;
    }
    chunks.push(current);
    current = '';
    currentBytes = 0;
    lastNewline = -1;
  };

  for (const character of text) {
    const bytes = Buffer.byteLength(character, 'utf8');
    while (currentBytes > 0 && currentBytes + bytes > maxBytes) {
      flushBeforeOversize();
    }
    current += character;
    currentBytes += bytes;
    if (character === '\n') lastNewline = current.length;
  }
  if (current) chunks.push(current);
  return chunks;
}

function makePage() {
  return { items: [], stepCount: 0, textBytes: 0 };
}

/**
 * Build the complete ordered page set for one turn.
 *
 * @param {object} input
 * @param {string[]} [input.prompts] Direct user prompt texts, in order.
 * @param {object[]} [input.steps] Current step DTOs without page numbers.
 * @param {string|null} [input.finalAnswer] Full final assistant text.
 * @returns {{ pages: object[][], stepPages: Map<string, number> }}
 */
export function buildTranscriptPages({ prompts = [], steps = [], finalAnswer = null } = {}) {
  const built = [];
  const stepPages = new Map();
  let page = null;

  const ensurePage = () => {
    if (page === null) {
      page = makePage();
      built.push(page);
    }
    return page;
  };
  const startNewPage = () => {
    page = null;
    return ensurePage();
  };

  const addText = (role, text) => {
    for (const chunk of splitRawTextIntoChunks(sanitizeText(String(text ?? '')))) {
      const bytes = Buffer.byteLength(chunk, 'utf8');
      let target = ensurePage();
      if (target.items.length > 0
        && (target.items.length >= PAGE_MAX_ITEMS || target.textBytes + bytes > PAGE_MAX_TEXT_BYTES)) {
        target = startNewPage();
      }
      target.items.push({ kind: 'text', role, text: chunk });
      target.textBytes += bytes;
    }
  };

  const addStep = (step) => {
    const detail = typeof step.detail === 'string' ? step.detail : '';
    const detailBytes = Buffer.byteLength(detail, 'utf8');
    let target = ensurePage();
    if (target.items.length > 0
      && (target.items.length >= PAGE_MAX_ITEMS
        || target.stepCount >= PAGE_MAX_STEPS
        || target.textBytes + detailBytes > PAGE_MAX_TEXT_BYTES)) {
      target = startNewPage();
    }
    const index = built.length - 1;
    const item = {
      kind: 'step',
      id: step.id,
      label: step.label,
      state: step.state,
      durationMs: step.durationMs,
      page: index,
    };
    if (detail) item.detail = detail;
    if (step.diff) item.diff = { added: step.diff.added, removed: step.diff.removed };
    target.items.push(item);
    target.stepCount += 1;
    target.textBytes += detailBytes;
    if (typeof step.id === 'string') stepPages.set(step.id, index);
  };

  const promptBlocks = (Array.isArray(prompts) ? prompts : [])
    .map((prompt) => sanitizeText(String(prompt ?? '')))
    .filter(Boolean);
  if (promptBlocks.length > 0) addText('user', promptBlocks.join('\n\n'));
  for (const step of Array.isArray(steps) ? steps : []) addStep(step);

  if (typeof finalAnswer === 'string' && finalAnswer) {
    // Keep step pages immutable after the turn finishes. The final answer is a
    // new contiguous suffix in the same scrollable transcript.
    page = null;
    addText('answer', finalAnswer);
  }

  return { pages: built.map((entry) => entry.items), stepPages };
}
