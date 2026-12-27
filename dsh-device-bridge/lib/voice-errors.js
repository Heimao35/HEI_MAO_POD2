/** Error messages and codes for the v5 voice-input extension. */

export const VOICE_INPUT_FEATURE = 'voice-input';

export const VOICE_ERROR_MESSAGES = Object.freeze({
  invalid_audio: '音频数据无效',
  asr_unavailable: '语音识别服务不可用',
  asr_timeout: '语音识别超时',
  asr_failed: '语音识别失败',
  empty_text: '没有识别到语音',
  text_too_long: '识别文字过长',
  unsupported: '设备不支持语音输入',
});

export const PROMPT_ERROR_MESSAGES = Object.freeze({
  unsupported: '设备不支持语音输入',
  no_session: '没有可用的活动会话',
  agent_busy: '当前会话正在运行',
  approval_pending: '当前有等待中的审批或选项问答',
  test_running: '设备测试正在进行中',
  invalid_text: '文本无效或过长',
  submit_failed: '提交任务失败',
});

export class VoiceInputError extends Error {
  constructor(code, options = {}) {
    super(VOICE_ERROR_MESSAGES[code] ?? VOICE_ERROR_MESSAGES.asr_failed);
    this.name = 'VoiceInputError';
    this.code = Object.hasOwn(VOICE_ERROR_MESSAGES, code) ? code : 'asr_failed';
    if (options.cause !== undefined) this.cause = options.cause;
  }
}

export function voiceErrorMessage(code) {
  return VOICE_ERROR_MESSAGES[code] ?? VOICE_ERROR_MESSAGES.asr_failed;
}

export function promptErrorMessage(code) {
  return PROMPT_ERROR_MESSAGES[code] ?? PROMPT_ERROR_MESSAGES.submit_failed;
}

/**
 * JSON strings can contain lone UTF-16 surrogates via \u escapes even though
 * their JSON bytes are valid. They cannot be emitted as valid UTF-8 text on the
 * device, so reject them before accepting a result or forwarding a prompt.
 */
export function isWellFormedString(value) {
  if (typeof value !== 'string') return false;
  if (typeof value.isWellFormed === 'function') return value.isWellFormed();
  for (let index = 0; index < value.length; index += 1) {
    const unit = value.charCodeAt(index);
    if (unit >= 0xD800 && unit <= 0xDBFF) {
      const next = value.charCodeAt(index + 1);
      if (!(next >= 0xDC00 && next <= 0xDFFF)) return false;
      index += 1;
    } else if (unit >= 0xDC00 && unit <= 0xDFFF) {
      return false;
    }
  }
  return true;
}
