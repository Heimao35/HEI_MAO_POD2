/**
 * Framing for the device link.
 *
 * A frame is a 4-byte big-endian payload length followed by one UTF-8 JSON
 * object. The simple LAN transport is plain TCP; this layer supplies message
 * boundaries and a hard size bound. It deliberately provides no encryption or
 * authentication.
 */

export const PROTOCOL_VERSION = 2;
export const MAX_FRAME_PAYLOAD = 8192;

export class ProtocolError extends Error {
  constructor(code, message) {
    super(message);
    this.name = 'ProtocolError';
    this.code = code;
  }
}

export function encodeMessage(message, maxPayload = MAX_FRAME_PAYLOAD) {
  let json;
  try {
    json = JSON.stringify(message);
  } catch (error) {
    throw new ProtocolError('unencodable', `message cannot be encoded as JSON: ${String(error?.message ?? error)}`);
  }
  if (json === undefined) {
    throw new ProtocolError('unencodable', 'message did not encode to a JSON value');
  }
  const payload = Buffer.from(json, 'utf8');
  if (payload.length === 0) {
    throw new ProtocolError('empty_frame', 'message encoded to an empty frame');
  }
  if (payload.length > maxPayload) {
    throw new ProtocolError('frame_too_large', `encoded message is ${payload.length} bytes; limit is ${maxPayload}`);
  }
  const frame = Buffer.allocUnsafe(4 + payload.length);
  frame.writeUInt32BE(payload.length, 0);
  payload.copy(frame, 4);
  return frame;
}

export function encodedMessageBytes(message) {
  return Buffer.byteLength(JSON.stringify(message), 'utf8');
}

export function isPlainObject(value) {
  return typeof value === 'object' && value !== null && !Array.isArray(value);
}

/** Incremental parser for one direction of a framed connection. */
export class FrameParser {
  constructor({ maxPayload = MAX_FRAME_PAYLOAD } = {}) {
    this.maxPayload = maxPayload;
    this.buffer = Buffer.alloc(0);
    this.expectedLength = null;
  }

  reset() {
    this.buffer = Buffer.alloc(0);
    this.expectedLength = null;
  }

  /**
   * Feed bytes and return all complete messages now available.
   * Throws ProtocolError when a frame is malformed or its JSON is invalid.
   */
  push(chunk) {
    if (!Buffer.isBuffer(chunk)) chunk = Buffer.from(chunk);
    if (chunk.length === 0) return [];
    this.buffer = this.buffer.length === 0 ? chunk : Buffer.concat([this.buffer, chunk]);
    const messages = [];
    for (;;) {
      if (this.expectedLength === null) {
        if (this.buffer.length < 4) break;
        const length = this.buffer.readUInt32BE(0);
        if (length < 2 || length > this.maxPayload) {
          throw new ProtocolError('invalid_frame_length', `frame length ${length} is outside 2..${this.maxPayload}`);
        }
        this.expectedLength = length;
        this.buffer = this.buffer.subarray(4);
      }
      if (this.buffer.length < this.expectedLength) break;
      const payload = this.buffer.subarray(0, this.expectedLength);
      this.buffer = this.buffer.subarray(this.expectedLength);
      this.expectedLength = null;
      let value;
      try {
        value = JSON.parse(payload.toString('utf8'));
      } catch {
        throw new ProtocolError('invalid_json', 'frame payload is not valid UTF-8 JSON');
      }
      if (!isPlainObject(value)) {
        throw new ProtocolError('invalid_message', 'frame payload must be a JSON object');
      }
      messages.push(value);
    }
    return messages;
  }
}
