import { randomBytes } from 'node:crypto';
import { validateUserQuestionAnswers } from './user-question.js';

function sessionIdOf(request) {
  return request?.agent?.session?.id ?? request?.agent?.id ?? null;
}

function questionAbortError(request, fallbackMessage = 'ask_user_question was aborted before the user answered') {
  const reason = request?.signal?.reason;
  return reason instanceof Error ? reason : new Error(fallbackMessage);
}

/**
 * One-device blocking-prompt queue.
 *
 * DSH can issue approvals and `ask_user_question` requests from independent
 * parallel tool calls. The device presents one blocking prompt at a time, so
 * both request kinds share this FIFO queue while preserving their own outcome
 * shapes. A device-owned prompt is not passed to `next()` until it delegates,
 * so DSH's browser prompt never opens while the device is handling it. A
 * disconnect, session switch, or plugin teardown resolves or rejects pending
 * requests according to their kind.
 *
 * Approval requests resolve to DSH approval outcomes such as `allowed-once`.
 * User-question requests resolve to `{ answers: [...] }` and reject when
 * cancelled; only a capable device is offered them by the bridge.
 */
export class ApprovalBroker {
  constructor({
    isDeviceReady = () => false,
    isCurrentSession = () => false,
    buildPrompt = () => null,
    sendPrompt = () => false,
    closePrompt = () => {},
    buildQuestionPrompt = () => null,
    sendQuestionPrompt = () => false,
    closeQuestionPrompt = () => {},
    log = console,
  } = {}) {
    this.isDeviceReady = isDeviceReady;
    this.isCurrentSession = isCurrentSession;
    this.buildPrompt = buildPrompt;
    this.sendPrompt = sendPrompt;
    this.closePrompt = closePrompt;
    this.buildQuestionPrompt = buildQuestionPrompt;
    this.sendQuestionPrompt = sendQuestionPrompt;
    this.closeQuestionPrompt = closeQuestionPrompt;
    this.log = log;
    this.entries = [];
    this.activeId = null;
  }

  get activeEntry() {
    return this.activeId ? this.entries.find((entry) => entry.id === this.activeId) ?? null : null;
  }

  activePromptForView() {
    const active = this.activeEntry;
    return active && active.kind === 'approval' && active.state === 'device' ? active.prompt : null;
  }

  activeQuestionForView() {
    const active = this.activeEntry;
    return active && active.kind === 'question' && active.state === 'device' ? active.prompt : null;
  }

  /** True while any approval or option-question wait is queued or active. */
  hasPending() {
    return this.entries.some((entry) => !entry.settled);
  }

  /**
   * Handle one `approval/request` waterfall. Returns the outcome promise. It
   * must return the downstream result when it decides not to take over.
   */
  handleRequest(request, next) {
    const sessionId = sessionIdOf(request);
    if (!sessionId || !this.isDeviceReady() || !this.isCurrentSession(sessionId)) {
      return next();
    }
    if (request?.signal?.aborted) return Promise.resolve('cancelled');

    let built;
    try {
      built = this.buildPrompt(request, sessionId);
    } catch (error) {
      this.log.warn?.(`cannot build device approval prompt: ${String(error?.message ?? error)}`);
      return next();
    }
    if (!built || built.ok !== true || !built.prompt) return next();

    const prompt = { ...built.prompt };
    prompt.id = prompt.id || `ap_${randomBytes(16).toString('hex')}`;
    return this.enqueue({
      kind: 'approval',
      request,
      next,
      sessionId,
      prompt,
    });
  }

  /**
   * Handle one `user-questions/request` waterfall for the ordinary,
   * option-based presentation. Special intents, timed questions and questions
   * without options are declined by the bridge's build callback and stay on the
   * desktop chain.
   */
  handleQuestionRequest(request, next) {
    if (request?.signal?.aborted) return Promise.reject(questionAbortError(request));
    const sessionId = sessionIdOf(request);
    if (!sessionId || !this.isDeviceReady() || !this.isCurrentSession(sessionId)) {
      return next();
    }

    let built;
    try {
      built = this.buildQuestionPrompt(request, sessionId);
    } catch (error) {
      this.log.warn?.(`cannot build device user-question prompt: ${String(error?.message ?? error)}`);
      return next();
    }
    if (!built || built.ok !== true || !built.prompt) return next();

    const prompt = { ...built.prompt };
    prompt.id = prompt.id || `uq_${randomBytes(16).toString('hex')}`;
    return this.enqueue({
      kind: 'question',
      request,
      next,
      sessionId,
      prompt,
    });
  }

  enqueue({ kind, request, next, sessionId, prompt }) {
    const entry = {
      id: prompt.id,
      kind,
      request,
      next,
      sessionId,
      prompt,
      state: 'queued',
      settled: false,
      nextCalled: false,
      deferred: Promise.withResolvers(),
      removeAbort: null,
    };

    this.entries.push(entry);
    if (request.signal) {
      const onAbort = () => this.handleEntryAbort(entry);
      request.signal.addEventListener('abort', onAbort, { once: true });
      entry.removeAbort = () => request.signal.removeEventListener('abort', onAbort);
    }

    this.activateNext();
    return entry.deferred.promise;
  }

  handleEntryAbort(entry) {
    if (entry.settled) return;
    if (entry.kind === 'approval') {
      this.cancelEntry(entry, 'cancelled');
      return;
    }
    if (entry.state === 'device') this.closePromptBestEffort(entry, 'cancelled');
    this.finishEntry(entry, undefined, questionAbortError(entry.request));
    this.activateNext();
  }

  activateNext() {
    if (this.activeId !== null) return;
    while (this.entries.length > 0) {
      const entry = this.entries.find((candidate) => !candidate.settled && candidate.state === 'queued');
      if (!entry) return;
      if (!this.isDeviceReady() || !this.isCurrentSession(entry.sessionId)) {
        this.delegateEntry(entry, 'device_unavailable');
        continue;
      }
      entry.state = 'device';
      this.activeId = entry.id;
      let sent = false;
      try {
        sent = entry.kind === 'question'
          ? this.sendQuestionPrompt(entry.prompt) === true
          : this.sendPrompt(entry.prompt) === true;
      } catch (error) {
        this.log.warn?.(`cannot send device ${entry.kind} prompt: ${String(error?.message ?? error)}`);
      }
      if (!sent) {
        entry.state = 'queued';
        this.activeId = null;
        this.delegateEntry(entry, 'send_failed');
        continue;
      }
      return;
    }
  }

  /** Apply an allow-once / deny decision from the authenticated device. */
  handleDeviceDecision(id, decision) {
    const entry = this.activeEntry;
    if (!entry || entry.kind !== 'approval' || entry.state !== 'device' || entry.id !== id) {
      return { ok: false, code: 'stale_approval' };
    }
    if (decision !== 'allow' && decision !== 'deny') {
      return { ok: false, code: 'invalid_decision' };
    }
    const outcome = decision === 'allow' ? 'allowed-once' : 'rejected';
    this.settleEntry(entry, outcome, decision === 'allow' ? 'allowed' : 'denied', true);
    this.activateNext();
    return { ok: true, outcome };
  }

  /**
   * Validate and apply one complete option-question answer batch. An invalid
   * batch leaves the prompt active so the device can correct it; a stale id is
   * rejected without affecting the active prompt.
   */
  handleDeviceQuestionAnswer(id, answers) {
    const entry = this.activeEntry;
    if (!entry || entry.kind !== 'question' || entry.state !== 'device' || entry.id !== id) {
      return { ok: false, code: 'stale_question' };
    }
    const validation = validateUserQuestionAnswers(entry.prompt, answers);
    if (!validation.ok) {
      return { ok: false, code: 'invalid_question_answer', reason: validation.reason };
    }
    this.settleEntry(entry, { answers: validation.answers }, 'answered', true);
    this.activateNext();
    return { ok: true };
  }

  /**
   * Called when the authenticated device leaves (or the plugin moves to a new
   * session). Pending requests go back to the normal DSH responder chain;
   * nothing is auto-approved or auto-answered.
   */
  delegateAll(reason = 'device_unavailable') {
    const pending = this.entries;
    this.entries = [];
    this.activeId = null;
    const waits = [];
    for (const entry of pending) {
      if (entry.settled) continue;
      const wasActive = entry.state === 'device';
      entry.state = 'delegated';
      entry.nextCalled = true;
      if (wasActive) this.closePromptBestEffort(entry, 'delegated');
      if (entry.request?.signal?.aborted) {
        if (entry.kind === 'question') this.finishEntry(entry, undefined, questionAbortError(entry.request));
        else this.finishEntry(entry, 'cancelled');
        continue;
      }
      waits.push(this.finishFromNext(entry, reason));
    }
    return Promise.allSettled(waits);
  }

  cancelForSession(sessionId, outcome = 'cancelled') {
    let cancelled = false;
    for (const entry of [...this.entries]) {
      if (entry.sessionId !== sessionId || entry.settled) continue;
      if (entry.state === 'device') this.closePromptBestEffort(entry, 'cancelled');
      if (entry.kind === 'question') {
        this.finishEntry(entry, undefined, questionAbortError(entry.request, 'ask_user_question was cancelled'));
      } else {
        this.finishEntry(entry, outcome);
      }
      cancelled = true;
    }
    if (cancelled) this.activateNext();
    return cancelled;
  }

  /**
   * Resolve every pending approval as cancelled and reject pending questions
   * without invoking DSH's desktop responder. Used on plugin unload so teardown
   * cannot wait forever for a human to answer a newly opened desktop popup.
   */
  cancelAll(outcome = 'cancelled') {
    const pending = this.entries;
    this.entries = [];
    this.activeId = null;
    for (const entry of pending) {
      if (entry.settled) continue;
      if (entry.state === 'device') this.closePromptBestEffort(entry, 'cancelled');
      entry.removeAbort?.();
      entry.removeAbort = null;
      entry.settled = true;
      entry.state = 'settled';
      if (entry.kind === 'question') {
        entry.deferred.reject(questionAbortError(entry.request, 'ask_user_question was cancelled'));
      } else {
        entry.deferred.resolve(outcome);
      }
    }
  }

  cancelEntry(entry, outcome = 'cancelled') {
    if (entry.settled) return;
    if (entry.state === 'device') this.closePromptBestEffort(entry, 'cancelled');
    this.finishEntry(entry, outcome);
    this.activateNext();
  }

  delegateEntry(entry, reason) {
    if (entry.settled) return entry.deferred.promise;
    if (entry.state === 'device') this.closePromptBestEffort(entry, 'delegated');
    if (entry.request?.signal?.aborted) {
      if (entry.kind === 'question') {
        this.finishEntry(entry, undefined, questionAbortError(entry.request));
        return entry.deferred.promise;
      }
      this.finishEntry(entry, 'cancelled');
      return entry.deferred.promise;
    }
    entry.state = 'delegated';
    entry.nextCalled = true;
    return this.finishFromNext(entry, reason);
  }

  finishFromNext(entry, reason) {
    let downstream;
    try {
      downstream = entry.next();
    } catch (error) {
      this.finishEntry(entry, undefined, error);
      return Promise.resolve();
    }
    return Promise.resolve(downstream).then(
      (outcome) => {
        this.finishEntry(entry, outcome);
      },
      (error) => {
        this.log.warn?.(`desktop ${entry.kind} fallback (${reason}) failed: ${String(error?.message ?? error)}`);
        this.finishEntry(entry, undefined, error);
      },
    );
  }

  settleEntry(entry, outcome, closeOutcome, sendClose) {
    if (entry.settled) return;
    if (sendClose) this.closePromptBestEffort(entry, closeOutcome);
    this.finishEntry(entry, outcome);
  }

  finishEntry(entry, outcome, error) {
    if (entry.settled) return;
    entry.settled = true;
    entry.state = 'settled';
    entry.removeAbort?.();
    entry.removeAbort = null;
    this.entries = this.entries.filter((candidate) => candidate !== entry);
    if (this.activeId === entry.id) this.activeId = null;
    if (error !== undefined) entry.deferred.reject(error);
    else entry.deferred.resolve(outcome);
  }

  closePromptBestEffort(entry, outcome) {
    try {
      if (entry.kind === 'question') this.closeQuestionPrompt(entry.prompt.id, outcome);
      else this.closePrompt(entry.prompt.id, outcome);
    } catch (error) {
      this.log.warn?.(`cannot close device ${entry.kind} prompt: ${String(error?.message ?? error)}`);
    }
  }

  close() {
    this.cancelAll('cancelled');
  }
}
