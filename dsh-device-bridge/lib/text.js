const ANSI_ESCAPE = /\u001b\[[0-?]*[ -/]*[@-~]/g;
const CONTROL_EXCEPT_LAYOUT = /[\u0000-\u0008\u000b\u000c\u000e-\u001f\u007f]/g;

/** Remove terminal control sequences and unprintable C0 controls, preserving layout. */
export function sanitizeText(value) {
  if (typeof value !== 'string') return '';
  return value
    .replace(ANSI_ESCAPE, '')
    .replace(/\r\n?/g, '\n')
    .replace(CONTROL_EXCEPT_LAYOUT, ' ')
    .replace(/[ \t]+\n/g, '\n')
    .replace(/\n{3,}/g, '\n\n')
    .trim();
}

export function oneLine(value, maxBytes = 96) {
  const text = sanitizeText(value).replace(/\s+/g, ' ').trim();
  return truncateUtf8(text, maxBytes);
}

/** Truncate on a Unicode code-point boundary and leave a visible ellipsis. */
export function truncateUtf8(value, maxBytes, { ellipsis = '…' } = {}) {
  const text = String(value ?? '');
  if (maxBytes <= 0) return '';
  if (Buffer.byteLength(text, 'utf8') <= maxBytes) return text;
  const ellipsisText = Buffer.byteLength(ellipsis, 'utf8') <= maxBytes ? ellipsis : '';
  const budget = maxBytes - Buffer.byteLength(ellipsisText, 'utf8');
  let used = 0;
  let out = '';
  for (const character of text) {
    const bytes = Buffer.byteLength(character, 'utf8');
    if (used + bytes > budget) break;
    out += character;
    used += bytes;
  }
  return out + ellipsisText;
}

/** Return both the bounded text and whether the input had to be shortened. */
export function boundedText(value, maxBytes, options) {
  const text = String(value ?? '');
  const truncated = Buffer.byteLength(text, 'utf8') > maxBytes;
  return { text: truncated ? truncateUtf8(text, maxBytes, options) : text, truncated };
}

export function errorText(error) {
  if (error instanceof Error) return sanitizeText(error.message || error.name || 'Error');
  if (typeof error === 'string') return sanitizeText(error);
  try {
    return sanitizeText(JSON.stringify(error));
  } catch {
    return sanitizeText(String(error));
  }
}
