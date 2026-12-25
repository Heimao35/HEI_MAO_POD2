/**
 * Line-change statistics for DSH's applied file diff metadata.
 *
 * DSH result metadata carries one `{ path, oldText, newText }` entry per
 * applied hunk. The two texts include surrounding context lines and omit the
 * `+`/`-`/` ` markers, so line counts cannot be derived by subtracting line
 * totals. They require a line-level LCS between the two hunk texts. Hunk text
 * is LF-normalized by DSH; no file content or path is sent to the device.
 */

function oldTextLines(text) {
  // `null` is DSH's explicit "no old lines" for a pure insertion. Empty string
  // on the old side represents one empty line because DSH only uses null for an
  // empty old side.
  if (text === null) return [];
  if (text === '') return [''];
  return text.split('\n');
}

function newTextLines(text) {
  // The new side has no null representation. An empty-string hunk has no new
  // lines (typically the final file's content became empty); a single blank
  // line is rare and its distinction is not recoverable from this metadata.
  if (text === '') return [];
  return text.split('\n');
}

/**
 * Length of the longest common subsequence of two line arrays.
 *
 * Common prefix/suffix lines are trimmed first; the remaining shortest edit
 * distance is found with Myers' O(ND) algorithm, then converted to an LCS
 * length. Memory is O(N + M) for the edit graph row.
 */
export function lineLcsLength(left, right) {
  const n = left.length;
  const m = right.length;
  if (n === 0 || m === 0) return 0;

  let start = 0;
  while (start < n && start < m && left[start] === right[start]) start += 1;
  let endLeft = n;
  let endRight = m;
  while (endLeft > start && endRight > start && left[endLeft - 1] === right[endRight - 1]) {
    endLeft -= 1;
    endRight -= 1;
  }
  const common = start + (n - endLeft);
  const a = left.slice(start, endLeft);
  const b = right.slice(start, endRight);
  const aLength = a.length;
  const bLength = b.length;
  if (aLength === 0 || bLength === 0) return common;

  const max = aLength + bLength;
  const offset = max + 1;
  const furthest = new Int32Array(2 * max + 3);
  for (let distance = 0; distance <= max; distance += 1) {
    for (let diagonal = -distance; diagonal <= distance; diagonal += 2) {
      let x;
      if (diagonal === -distance
        || (diagonal !== distance
          && furthest[offset + diagonal - 1] < furthest[offset + diagonal + 1])) {
        x = furthest[offset + diagonal + 1];
      } else {
        x = furthest[offset + diagonal - 1] + 1;
      }
      let y = x - diagonal;
      while (x < aLength && y < bLength && a[x] === b[y]) {
        x += 1;
        y += 1;
      }
      furthest[offset + diagonal] = x;
      if (x >= aLength && y >= bLength) {
        return common + ((aLength + bLength - distance) / 2);
      }
    }
  }
  return common;
}

/**
 * Count logical lines in file content, where a final newline terminates the
 * last line rather than starting an extra empty one. DSH's write `create`
 * result has no diff metadata, so the bridge uses the content line count for
 * that operation and reports zero removed lines.
 */
export function countTextLines(text) {
  if (typeof text !== 'string' || text === '') return 0;
  let newlines = 0;
  for (const character of text) {
    if (character === '\n') newlines += 1;
  }
  return newlines + (text.endsWith('\n') ? 0 : 1);
}

/** Count added and removed lines between two line arrays. */
export function countLineArrayChanges(left, right) {
  const lcs = lineLcsLength(left, right);
  return {
    added: right.length - lcs,
    removed: left.length - lcs,
  };
}

/** Count added and removed lines for one DSH hunk. */
export function countTextLineChanges(oldText, newText) {
  return countLineArrayChanges(oldTextLines(oldText), newTextLines(newText));
}

/**
 * Narrow DSH result `meta` into line counts, or null when no valid diff exists.
 * A malformed diff entry invalidates the whole summary, matching DSH's own
 * defensive narrowing instead of emitting partially fabricated statistics.
 */
export function diffStatsFromMeta(meta) {
  if (!meta || typeof meta !== 'object' || Array.isArray(meta)) return null;
  const diffs = meta.diffs;
  if (!Array.isArray(diffs) || diffs.length === 0) return null;
  let added = 0;
  let removed = 0;
  for (const diff of diffs) {
    if (!diff || typeof diff !== 'object' || Array.isArray(diff)) return null;
    if (diff.oldText !== null && typeof diff.oldText !== 'string') return null;
    if (typeof diff.newText !== 'string') return null;
    const counts = countTextLineChanges(diff.oldText, diff.newText);
    added += counts.added;
    removed += counts.removed;
  }
  if (added === 0 && removed === 0) return null;
  return { added, removed };
}
