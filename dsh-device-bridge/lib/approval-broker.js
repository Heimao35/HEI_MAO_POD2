import { randomBytes } from 'node:crypto';

function sessionIdOf(request) {
  return request?.agent?.session?.id ?? request?.agent?.id ?? null;
}

/**
 * One-device approval takeover.
 *
 * While a device is authenticated and the request belongs to the mirrored
 * session, this listener owns the Cordis `approval/request` waterfall. It does
 * not call `next()` until it delegates, so DSH's own browser approval prompt is
 * never shown for that request while the device is handling it. A disconnect
 * or a session switch delegates pending decisions back to the normal chain.
 */
export class ApprovalBroker {
  constructor({
    isDeviceReady = () => false,
    isCurrentSession = () => false,
    buildPrompt = () => null,
    sendPrompt = () => false,
    closePrompt = () => {},
    log = console,
  } = {}) {
    this.isDeviceReady = isDeviceReady;
    this.isCurrentSession = isCurrentSession;
    this.buildPrompt = buildPrompt;
    this.sendPrompt = sendPrompt;
    this.closePrompt = closePrompt;
    this.log = log;
    this.entries = [];
    this.activeId = null;
  }

  get activeEntry() {
    return this.activeId ? this.entries.find((entry) => entry.id === this.activeId) ?? null : null;
  }

  activePromptForView() {
    const active = this.activeEntry;
    return active && active.state === 'device' ? active.prompt : null;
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
    const entry = {
      id: prompt.id,
      request,
      next,
      sessionId,
      prompt,
      state: 'queued',
      settled: false,
      nextCalled: false,
      deferred: Promise.withResolvers(),
      removeAbort: null,
      closeOutcome: null,
    };

    this.entries.push(entry);
    if (request.signal) {
      const onAbort = () => this.cancelEntry(entry, 'cancelled');
      request.signal.addEventListener('abort', onAbort, { once: true });
      entry.removeAbort = () => request.signal.removeEventListener('abort', onAbort);
    }

    this.activateNext();
    return entry.deferred.promise;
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
        sent = this.sendPrompt(entry.prompt) === true;
      } catch (error) {
        this.log.warn?.(`cannot send device approval prompt: ${String(error?.message ?? error)}`);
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
    if (!entry || entry.state !== 'device' || entry.id !== id) {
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
   * Called when the authenticated device leaves (or the plugin moves to a new
   * session). Pending approvals go back to the normal DSH responder chain;
   * nothing is auto-approved.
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
      if (wasActive) this.closePromptBestEffort(entry.prompt.id, 'delegated');
      if (entry.request?.signal?.aborted) {
        this.finishEntry(entry, 'cancelled');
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
      const wasActive = entry.state === 'device';
      if (wasActive) this.closePromptBestEffort(entry.prompt.id, 'cancelled');
      this.finishEntry(entry, outcome);
      cancelled = true;
    }
    if (cancelled) this.activateNext();
    return cancelled;
  }

  /**
   * Resolve every device-owned approval as cancelled without invoking DSH's
   * desktop responder. Used on plugin unload so teardown cannot wait forever
   * for a human to answer a newly opened desktop popup.
   */
  cancelAll(outcome = 'cancelled') {
    const pending = this.entries;
    this.entries = [];
    this.activeId = null;
    for (const entry of pending) {
      if (entry.settled) continue;
      if (entry.state === 'device') this.closePromptBestEffort(entry.prompt.id, 'cancelled');
      entry.removeAbort?.();
      entry.removeAbort = null;
      entry.settled = true;
      entry.state = 'settled';
      entry.deferred.resolve(outcome);
    }
  }

  cancelEntry(entry, outcome = 'cancelled') {
    if (entry.settled) return;
    if (entry.state === 'device') this.closePromptBestEffort(entry.prompt.id, 'cancelled');
    this.finishEntry(entry, outcome);
    this.activateNext();
  }

  delegateEntry(entry, reason) {
    if (entry.settled) return entry.deferred.promise;
    if (entry.state === 'device') this.closePromptBestEffort(entry.prompt.id, 'delegated');
    if (entry.request?.signal?.aborted) {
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
        this.log.warn?.(`desktop approval fallback (${reason}) failed: ${String(error?.message ?? error)}`);
        this.finishEntry(entry, undefined, error);
      },
    );
  }

  settleEntry(entry, outcome, closeOutcome, sendClose) {
    if (entry.settled) return;
    if (sendClose) this.closePromptBestEffort(entry.prompt.id, closeOutcome);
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

  closePromptBestEffort(id, outcome) {
    try {
      this.closePrompt(id, outcome);
    } catch (error) {
      this.log.warn?.(`cannot close device approval prompt: ${String(error?.message ?? error)}`);
    }
  }

  close() {
    this.cancelAll('cancelled');
  }
}
