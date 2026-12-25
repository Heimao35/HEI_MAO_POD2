import test from 'node:test';
import assert from 'node:assert/strict';
import {
  countLineArrayChanges,
  countTextLineChanges,
  countTextLines,
  diffStatsFromMeta,
  lineLcsLength,
} from '../lib/diff-stats.js';

function referenceLcs(left, right) {
  const rows = Array.from({ length: left.length + 1 }, () => new Int32Array(right.length + 1));
  for (let i = 1; i <= left.length; i += 1) {
    for (let j = 1; j <= right.length; j += 1) {
      rows[i][j] = left[i - 1] === right[j - 1]
        ? rows[i - 1][j - 1] + 1
        : Math.max(rows[i - 1][j], rows[i][j - 1]);
    }
  }
  return rows[left.length][right.length];
}

test('diff statistics count changed lines through hunk context instead of subtracting totals', () => {
  // The hunk texts include context lines. Only b/c and x/y are changed.
  assert.deepEqual(countTextLineChanges('a\nb\nc\nd', 'a\nx\ny\nd'), { added: 2, removed: 2 });
  assert.deepEqual(countTextLineChanges(null, 'one\ntwo\nthree'), { added: 3, removed: 0 });
  assert.deepEqual(countTextLineChanges('one\ntwo', ''), { added: 0, removed: 2 });
  assert.deepEqual(countTextLineChanges('same', 'same'), { added: 0, removed: 0 });
  assert.deepEqual(countLineArrayChanges(['a', 'b'], ['a', 'c', 'b']), { added: 1, removed: 0 });
});

test('file content line counts do not turn a final newline into an extra line', () => {
  assert.equal(countTextLines(''), 0);
  assert.equal(countTextLines('one'), 1);
  assert.equal(countTextLines('one\n'), 1);
  assert.equal(countTextLines('one\ntwo'), 2);
  assert.equal(countTextLines('one\ntwo\n'), 2);
  assert.equal(countTextLines('\n'), 1);
  assert.equal(countTextLines('\n\n'), 2);
});

test('multiple applied hunks are summed and malformed metadata yields no statistics', () => {
  assert.deepEqual(diffStatsFromMeta({
    diffs: [
      { path: 'a.txt', oldText: 'a\nb\nc', newText: 'a\nb\nc\nd' },
      { path: 'a.txt', oldText: 'x\ny', newText: 'x\nz' },
    ],
  }), { added: 2, removed: 1 });

  assert.equal(diffStatsFromMeta(null), null);
  assert.equal(diffStatsFromMeta({}), null);
  assert.equal(diffStatsFromMeta({ diffs: [] }), null);
  assert.equal(diffStatsFromMeta({ diffs: [{ oldText: 'a', newText: 'a' }] }), null);
  assert.equal(diffStatsFromMeta({ diffs: [{ oldText: null, newText: 'a' }, { oldText: 1, newText: 'b' }] }), null);
  assert.equal(diffStatsFromMeta({ diffs: [{ oldText: null, newText: 1 }] }), null);
});

test('the Myers LCS implementation agrees with dynamic programming on small arrays', () => {
  let state = 0x12345678;
  const random = () => {
    state = (Math.imul(state, 1664525) + 1013904223) >>> 0;
    return state;
  };
  for (let trial = 0; trial < 500; trial += 1) {
    const left = Array.from({ length: random() % 9 }, () => 'abcd'[random() % 4]);
    const right = Array.from({ length: random() % 9 }, () => 'abcd'[random() % 4]);
    assert.equal(
      lineLcsLength(left, right),
      referenceLcs(left, right),
      `LCS mismatch for ${JSON.stringify(left)} vs ${JSON.stringify(right)}`,
    );
  }
});
