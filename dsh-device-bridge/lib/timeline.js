import { boundedText, oneLine, sanitizeText, truncateUtf8 } from './text.js';

/** Upper bound used before an approval is allowed to stay on the device. */
export const TOOL_APPROVAL_TEXT_MAX = 1600;
const APPROVAL_VALUE_MAX = 1024;

/** One-line command description shown under a command step on the device. */
export const COMMAND_SUMMARY_MAX_BYTES = 200;

export function contentText(content) {
  if (typeof content === 'string') return sanitizeText(content);
  if (!Array.isArray(content)) return '';
  const parts = [];
  for (const block of content) {
    if (typeof block === 'string') {
      const text = sanitizeText(block);
      if (text) parts.push(text);
      continue;
    }
    if (!block || typeof block !== 'object') continue;
    const type = typeof block.type === 'string' ? block.type : '';
    if (type === 'text' || type === 'input_text' || type === 'output_text') {
      const text = sanitizeText(block.text);
      if (text) parts.push(text);
      continue;
    }
    if (type === 'tool-call' || type === 'tool_call' || type === 'reasoning' || type === 'thinking'
      || type === 'image' || type === 'image_url' || type === 'file') {
      continue;
    }
    // Unknown future blocks are ignored unless they carry a plain text field.
    if (typeof block.text === 'string') {
      const text = sanitizeText(block.text);
      if (text) parts.push(text);
    }
  }
  return parts.join('\n').trim();
}

export function messageText(message) {
  if (typeof message === 'string') return sanitizeText(message);
  if (!message || typeof message !== 'object') return '';
  return contentText(message.content);
}

export function parseToolArguments(value) {
  if (typeof value === 'string') {
    const text = value.trim();
    if (!text) return { value: {}, source: 'object', raw: '' };
    try {
      const parsed = JSON.parse(text);
      if (parsed && typeof parsed === 'object' && !Array.isArray(parsed)) {
        return { value: parsed, source: 'object', raw: text };
      }
      return { value: parsed, source: 'json', raw: text };
    } catch {
      return { value: {}, source: 'string', raw: text };
    }
  }
  if (value && typeof value === 'object' && !Array.isArray(value)) {
    return { value, source: 'object', raw: null };
  }
  if (value === undefined || value === null) return { value: {}, source: 'object', raw: null };
  return { value, source: 'other', raw: null };
}

function firstString(object, keys) {
  if (!object || typeof object !== 'object' || Array.isArray(object)) return null;
  for (const key of keys) {
    const value = object[key];
    if (typeof value === 'string' && value.trim() !== '') return value;
  }
  return null;
}

function compactValue(value) {
  if (typeof value === 'string') {
    const total = Buffer.byteLength(value, 'utf8');
    const visible = total > 4096 ? truncateUtf8(value, 4096) : value;
    const text = oneLine(visible, 220);
    return total > 220 ? `${text} (+${total} 字节)` : text;
  }
  if (value === null || value === undefined) return String(value);
  if (typeof value === 'number' || typeof value === 'boolean') return String(value);
  if (Array.isArray(value)) return `[${value.length} 项]`;
  if (typeof value === 'object') return `{${Object.keys(value).length} 个字段}`;
  return String(value);
}

function hasOversizedValue(value, depth = 0) {
  if (depth > 5) return true;
  if (typeof value === 'string') return Buffer.byteLength(value, 'utf8') > APPROVAL_VALUE_MAX;
  if (!value || typeof value !== 'object') return false;
  if (Array.isArray(value)) return value.some((item) => hasOversizedValue(item, depth + 1));
  return Object.values(value).some((item) => hasOversizedValue(item, depth + 1));
}

function compactObjectText(value) {
  if (value === null || value === undefined) return '';
  if (typeof value !== 'object') return sanitizeText(String(value));
  if (Array.isArray(value)) return `数组，共 ${value.length} 项`;
  const lines = [];
  for (const [key, item] of Object.entries(value)) {
    if (key === 'content' && typeof item === 'string' && item.length > 160) {
      lines.push(`${key}: <内容 ${Buffer.byteLength(item, 'utf8')} 字节>`);
    } else if (item && typeof item === 'object') {
      lines.push(`${key}: ${compactValue(item)}`);
    } else {
      lines.push(`${key}: ${compactValue(item)}`);
    }
  }
  return lines.join('\n');
}

function rawArgumentText(parsed) {
  if (parsed.source === 'string') {
    const visible = Buffer.byteLength(parsed.raw, 'utf8') > 4096 ? truncateUtf8(parsed.raw, 4096) : parsed.raw;
    return sanitizeText(visible);
  }
  if (parsed.source === 'json') {
    try {
      return sanitizeText(JSON.stringify(parsed.value, null, 2));
    } catch {
      return sanitizeText(String(parsed.value));
    }
  }
  if (parsed.source === 'other') return sanitizeText(String(parsed.value));
  return '';
}

/**
 * Produce two renderings of one tool call:
 *  - display: a compact timeline description;
 *  - approval: a bounded, complete description for the approval surface.
 *
 * For a shell-like call, the command is the approval subject. For other tools,
 * all arguments must fit as-is; otherwise `complete` is false and the approval
 * is delegated to the desktop instead of showing an incomplete device prompt.
 */
export function describeToolCall(toolName, rawArguments) {
  const parsed = parseToolArguments(rawArguments);
  const args = parsed.value;
  const command = firstString(args, ['command', 'cmd', 'script', 'code']);
  const cwd = firstString(args, ['workdir', 'cwd', 'directory', 'dir']);

  if (command !== null) {
    const rawBytes = Buffer.byteLength(command, 'utf8');
    const visible = rawBytes > 2048 ? truncateUtf8(command, 2048) : command;
    const text = sanitizeText(visible);
    return {
      text,
      approvalText: text,
      cwd: cwd ? sanitizeText(cwd) : null,
      complete: rawBytes <= TOOL_APPROVAL_TEXT_MAX,
      isCommand: true,
    };
  }

  if (parsed.source === 'object' && Object.keys(args).length === 0) {
    return { text: '', approvalText: '', cwd: cwd ? sanitizeText(cwd) : null, complete: true, isCommand: false };
  }

  const rawBytes = parsed.raw !== null ? Buffer.byteLength(parsed.raw, 'utf8') : null;
  const oversizedValue = hasOversizedValue(args);
  const tooLargeForFullText = oversizedValue || (rawBytes !== null && rawBytes > TOOL_APPROVAL_TEXT_MAX * 4);
  let fullJson = '';
  if (!tooLargeForFullText) {
    if (parsed.source === 'object') {
      try {
        fullJson = sanitizeText(JSON.stringify(args, null, 2));
      } catch {
        fullJson = '';
      }
    } else {
      fullJson = rawArgumentText(parsed);
    }
  }

  const complete = fullJson.length > 0 && Buffer.byteLength(fullJson, 'utf8') <= TOOL_APPROVAL_TEXT_MAX;
  const compact = parsed.source === 'object' ? compactObjectText(args) : (fullJson || rawArgumentText(parsed));
  const display = complete ? fullJson : compact;
  return {
    text: display,
    approvalText: complete ? fullJson : display,
    cwd: cwd ? sanitizeText(cwd) : null,
    complete,
    isCommand: false,
  };
}

export function directUserMessage(event) {
  return event?.type === 'user/message' && event?.data?.source?.kind === 'user';
}

/**
 * Return only the short human description supplied for a command tool call.
 *
 * The device transcript shows the command's `description` as an indented second
 * line. The actual command line, working directory, other arguments and tool
 * result remain off the device; approval prompts continue to carry the command
 * as the thing the user is approving. No fallback is generated when the tool
 * call omitted a description.
 */
export function toolCommandSummary(rawArguments, maxBytes = COMMAND_SUMMARY_MAX_BYTES) {
  const parsed = parseToolArguments(rawArguments);
  const description = firstString(parsed.value, ['description']);
  if (description === null) return null;
  const text = oneLine(sanitizeText(description), maxBytes);
  return text || null;
}

export function toolResultCallId(event) {
  const data = event?.data ?? {};
  return data.message?.toolCallId
    ?? data.message?.source?.callId
    ?? data.callId
    ?? data.message?.callId
    ?? data.toolCallId
    ?? null;
}

export function toolResultIsError(event) {
  return event?.data?.message?.isError === true
    || event?.data?.isError === true
    || event?.data?.error != null;
}

export function toolResultText(event) {
  const message = event?.data?.message;
  const fromContent = messageText(message);
  const error = event?.data?.error;
  if (typeof error === 'string' && error.trim()) return truncateUtf8(sanitizeText(error), 240);
  if (error && typeof error === 'object') {
    const text = typeof error.message === 'string' ? error.message : errorTextFromObject(error);
    if (text) return truncateUtf8(sanitizeText(text), 240);
  }
  if (fromContent) return boundedText(fromContent, 240).text;
  return '';
}

function errorTextFromObject(value) {
  try {
    return sanitizeText(JSON.stringify(value));
  } catch {
    return '';
  }
}

export function resultTextForItem(event, isError) {
  if (!isError) return '';
  return toolResultText(event);
}

export function turnEndReasonKind(event) {
  return typeof event?.data?.reason?.kind === 'string' ? event.data.reason.kind : null;
}

export function titleFromSession(session) {
  const candidates = [
    session?.title,
    session?.name,
    session?.label,
    session?.summary?.title,
    session?.summary?.name,
    session?.meta?.title,
    session?.meta?.name,
    session?.header?.title,
  ];
  for (const value of candidates) {
    if (typeof value === 'string' && value.trim()) return oneLine(value, 160);
  }
  return null;
}

export function cwdFromSession(session) {
  const cwd = session?.header?.cwd ?? session?.meta?.cwd ?? session?.cwd;
  return typeof cwd === 'string' && cwd.trim() ? sanitizeText(cwd) : null;
}
