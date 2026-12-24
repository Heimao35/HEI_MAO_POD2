import test from 'node:test';
import assert from 'node:assert/strict';
import { encodeMessage, FrameParser, ProtocolError, MAX_FRAME_PAYLOAD, PROTOCOL_VERSION } from '../lib/frames.js';

test('frame round trip and incremental parsing', () => {
  const first = encodeMessage({ v: PROTOCOL_VERSION, type: 'hello', value: '你好' });
  const second = encodeMessage({ v: PROTOCOL_VERSION, type: 'second', n: 2 });
  const joined = Buffer.concat([first, second]);
  const parser = new FrameParser();
  assert.deepEqual(parser.push(joined.subarray(0, 2)), []);
  assert.deepEqual(parser.push(joined.subarray(2, 7)), []);
  assert.deepEqual(parser.push(joined.subarray(7)), [
    { v: PROTOCOL_VERSION, type: 'hello', value: '你好' },
    { v: PROTOCOL_VERSION, type: 'second', n: 2 },
  ]);
});

test('malformed frame sizes and JSON are rejected', () => {
  assert.throws(
    () => new FrameParser().push(Buffer.from([0, 0, 0, 1, 0x00])),
    (error) => error instanceof ProtocolError && error.code === 'invalid_frame_length',
  );
  assert.throws(
    () => new FrameParser().push(Buffer.from([0, 0, 0, 2, 0x7b, 0x7b])),
    (error) => error instanceof ProtocolError && error.code === 'invalid_json',
  );
});

test('outgoing frames are bounded', () => {
  assert.throws(
    () => encodeMessage({ v: PROTOCOL_VERSION, value: 'x'.repeat(MAX_FRAME_PAYLOAD) }),
    (error) => error instanceof ProtocolError && error.code === 'frame_too_large',
  );
  const parser = new FrameParser();
  assert.deepEqual(parser.push(encodeMessage({ v: PROTOCOL_VERSION, type: 'x' })), [{ v: PROTOCOL_VERSION, type: 'x' }]);
});
