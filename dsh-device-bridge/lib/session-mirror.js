import { createHash, randomBytes } from 'node:crypto';
import {
  cwdFromSession,
  describeToolCall,
  directUserMessage,
  messageText,
  parseToolArguments,
  titleFromSession,
  toolCommandSummary,
  toolResultCallId,
  toolResultIsError,
  turnEndReasonKind,
} from './timeline.js';
import { COMMAND_LABEL, THINK_LABEL, toolStepLabel } from './step-labels.js';
import { countTextLines, diffStatsFromMeta } from './diff-stats.js';
import { buildTranscriptPages } from './transcript-pages.js';
import { boundedText, errorText, oneLine, sanitizeText } from './text.js';

const SESSION_TITLE_MAX = 160;
const STEP_ID_MAX_BYTES = 96;
const MAX_TOOL_RECORDS = 128;

function sessionIdOf(agent) {
  return agent?.session?.id ?? agent?.id ?? null;
}

function safeSeq(session) {
  return Number.isSafeInteger(session?.seq) ? session.seq : 0;
}

function eventTime(event) {
  const time = event?.time;
  return Number.isFinite(time) && time > 0 ? Math.floor(time) : Date.now();
}

function eventTurnNumber(event) {
  const turn = event?.data?.turn;
  return Number.isSafeInteger(turn) ? turn : null;
}

function eventStepKey(event) {
  const step = event?.data?.step;
  if (Number.isSafeInteger(step)) return String(step);
  if (event?.seq != null) return `seq:${event.seq}`;
  return `time:${eventTime(event)}`;
}

function boundedStepId(prefix, raw) {
  const value = String(raw ?? '');
  const candidate = `${prefix}:${value}`;
  if (Buffer.byteLength(candidate, 'utf8') <= STEP_ID_MAX_BYTES) return candidate;
  return `${prefix}:${createHash('sha256').update(value, 'utf8').digest('hex').slice(0, 32)}`;
}

function toolStepId(callId) {
  return boundedStepId('tool', callId);
}

function thinkStepId(turn, stepKey) {
  return boundedStepId('think', `${turn}:${stepKey}`);
}

function writeCreateStats(toolName, rawArguments) {
  const name = typeof toolName === 'string' ? toolName.trim().toLowerCase() : '';
  if (name !== 'write' && name !== 'write_file') return null;
  const parsed = parseToolArguments(rawArguments);
  if (typeof parsed.value?.content !== 'string') return null;
  const added = countTextLines(parsed.value.content);
  if (added <= 0) return null;
  return { added, removed: 0 };
}

function makeTurn(turn) {
  return {
    id: turn,
    steps: [],
    stepById: new Map(),
    thinkByStep: new Map(),
    lastAssistantText: '',
    lastAssistantHasMessage: false,
    finalAnswer: null,
    ended: false,
    promptTexts: [],
    promptIds: new Set(),
    pageCount: 0,
    stepPages: new Map(),
  };
}

function stepDto(step, now = Date.now()) {
  let durationMs = Number.isFinite(step.durationMs) ? step.durationMs : 0;
  if (step.state === 'running' && Number.isFinite(step.startedAt)) {
    durationMs = now - step.startedAt;
  }
  const dto = {
    id: step.id,
    label: step.label,
    state: step.state,
    durationMs: Math.max(0, Math.round(durationMs)),
  };
  if (typeof step.detail === 'string' && step.detail) dto.detail = step.detail;
  if (step.diff && Number.isFinite(step.diff.added) && Number.isFinite(step.diff.removed)) {
    dto.diff = { added: step.diff.added, removed: step.diff.removed };
  }
  return dto;
}

function messageIdOf(message) {
  return typeof message?.id === 'string' && message.id.length > 0 ? message.id : null;
}

/**
 * In-memory view of live root DSH sessions.
 *
 * Only the currently focused session is published to the bridge. Each session
 * keeps its newest turn: the turn is the unit displayed on the device, and a
 * new `turn/start` (or a newer turn number on an event) discards the previous
 * turn's transcript. The complete current turn is kept in memory on the PC and
 * exposed as bounded pages (protocol v5): direct user prompts, all thinking and
 * tool step rows, and the full final answer. Intermediate assistant text, raw
 * command arguments and tool results are never sent to the device. Command steps
 * may carry one short human `description` line, and successful file-mutation
 * steps may carry line-change counts derived from DSH's applied diff metadata.
 *
 * The approval broker still needs tool argument context. That context stays in
 * `toolCalls` and is deliberately not part of the device transcript.
 */
export class SessionMirror {
  constructor({
    getTitle = () => null,
    log = () => {},
    hooks = {},
  } = {}) {
    this.getTitle = getTitle;
    this.log = log;
    this.hooks = hooks;
    this.sessions = new Map();
    this.currentId = null;
    this.binding = null;
    this.turnSequence = 0;
    // undefined means no UI focus report yet (fallback selection applies);
    // null means the UI reports that no session is focused.
    this.focusSessionId = undefined;
  }

  // ------------------------------------------------------------------
  // Focus and session selection
  // ------------------------------------------------------------------

  /**
   * Apply one DSH-focused session report. A string selects that root session
   * only when it is currently live; null clears the device view. Passing
   * undefined is not accepted over the wire and only exists for tests that
   * want to restore fallback mode.
   */
  setFocusedSession(sessionId) {
    if (sessionId === undefined) this.focusSessionId = undefined;
    else this.focusSessionId = typeof sessionId === 'string' && sessionId.length > 0 ? sessionId : null;
    return this.applyFocusedSelection();
  }

  /** Reconcile currentId with the authoritative UI focus, if it is known. */
  applyFocusedSelection() {
    if (this.focusSessionId === undefined) return false;
    const target = this.focusSessionId && this.sessions.has(this.focusSessionId)
      ? this.focusSessionId
      : null;
    if (this.currentId === target) return false;
    if (this.currentId !== null) this.callHook('onBeforeSessionChange', target);
    this.currentId = target;
    this.binding = target ? randomBytes(16).toString('hex') : null;
    this.callHook('onReset');
    return true;
  }

  // ------------------------------------------------------------------
  // Session discovery and selection
  // ------------------------------------------------------------------

  titleFor(session) {
    let title = null;
    try {
      title = this.getTitle(session);
    } catch (error) {
      this.log.warn?.(`cannot read session title: ${String(error?.message ?? error)}`);
    }
    if (typeof title === 'object' && title !== null) title = title.title ?? title.text;
    if (typeof title !== 'string' || title.trim() === '') title = titleFromSession(session);
    if (typeof title !== 'string' || title.trim() === '') title = 'DSH 会话';
    return boundedText(oneLine(sanitizeText(title), SESSION_TITLE_MAX), SESSION_TITLE_MAX).text;
  }

  addAgent(agent, { select = true } = {}) {
    const id = sessionIdOf(agent);
    if (!id) return null;
    let record = this.sessions.get(id);
    if (!record) {
      const session = agent.session;
      record = {
        id,
        agent,
        session,
        title: this.titleFor(session),
        running: agent.status === 'running',
        cwd: cwdFromSession(session),
        lastActivityAt: Date.now(),
        lastSeq: safeSeq(session),
        toolCalls: new Map(),
        pendingPrompts: [],
        currentTurn: makeTurn(null),
      };
      this.sessions.set(id, record);
    } else {
      record.agent = agent;
      record.session = agent.session;
      record.title = this.titleFor(agent.session);
      record.cwd = cwdFromSession(agent.session);
      if (typeof agent.status === 'string') record.running = agent.status === 'running';
    }

    if (this.focusSessionId !== undefined) {
      if (select) this.applyFocusedSelection();
      return record;
    }
    if (select && !this.currentId) this.select(id, { select: true, initial: true });
    return record;
  }

  seedAgents(agents) {
    for (const agent of agents) this.addAgent(agent, { select: false });
    if (this.focusSessionId !== undefined) {
      this.applyFocusedSelection();
      return;
    }
    if (!this.currentId && this.sessions.size > 0) {
      const chosen = this.chooseFallback();
      if (chosen) this.select(chosen.id, { select: true, initial: true });
    }
  }

  chooseFallback(excludeId = null) {
    const candidates = [...this.sessions.values()].filter((record) => record.id !== excludeId);
    candidates.sort((left, right) => {
      if (left.running !== right.running) return left.running ? -1 : 1;
      if (left.lastActivityAt !== right.lastActivityAt) return right.lastActivityAt - left.lastActivityAt;
      return right.lastSeq - left.lastSeq;
    });
    return candidates[0] ?? null;
  }

  select(id, { select = true, initial = false } = {}) {
    if (!select) return false;
    if (!this.sessions.has(id)) return false;
    if (this.currentId === id) return false;
    if (!initial && this.currentId !== null) this.callHook('onBeforeSessionChange', id);
    this.currentId = id;
    this.binding = randomBytes(16).toString('hex');
    this.callHook('onReset');
    return true;
  }

  removeSession(id) {
    const record = this.sessions.get(id);
    if (!record) return;
    const wasCurrent = this.currentId === id;
    this.sessions.delete(id);
    if (!wasCurrent) return;
    if (this.focusSessionId !== undefined) {
      this.applyFocusedSelection();
      return;
    }
    this.callHook('onBeforeSessionChange', this.chooseFallback()?.id ?? null);
    const next = this.chooseFallback();
    this.currentId = next?.id ?? null;
    this.binding = next ? randomBytes(16).toString('hex') : null;
    this.callHook('onReset');
  }

  getCurrentRecord() {
    return this.currentId ? this.sessions.get(this.currentId) ?? null : null;
  }

  getCurrentId() {
    return this.currentId;
  }

  getCurrentBinding() {
    return this.binding;
  }

  getCurrentAgent() {
    return this.getCurrentRecord()?.agent ?? null;
  }

  isCurrent(id) {
    return typeof id === 'string' && id === this.currentId && this.sessions.has(id);
  }

  getView() {
    const record = this.getCurrentRecord();
    if (!record) {
      return {
        session: null,
        binding: null,
        runState: 'idle',
        turn: null,
        pageCount: 0,
        latestPage: null,
        steps: [],
        finalAnswer: null,
      };
    }
    const turn = record.currentTurn;
    this.rebuildTurnPages(turn);
    return {
      session: { title: record.title },
      binding: this.binding,
      runState: record.running ? 'running' : 'idle',
      turn: turn.id,
      pageCount: turn.pageCount,
      latestPage: turn.pageCount > 0 ? turn.pageCount - 1 : null,
      steps: turn.steps.map((step) => this.stepDtoForTurn(turn, step)),
      finalAnswer: turn.finalAnswer ? { ...turn.finalAnswer } : null,
    };
  }

  /** Recompute the bounded page layout and step-to-page lookup for one turn. */
  rebuildTurnPages(turn) {
    const built = buildTranscriptPages({
      prompts: turn.promptTexts,
      steps: turn.steps.map((step) => stepDto(step)),
      finalAnswer: turn.finalAnswer?.text ?? null,
    });
    turn.pageCount = built.pages.length;
    turn.stepPages = built.stepPages;
    return built;
  }

  /** Step DTO plus the page index the step currently belongs to. */
  stepDtoForTurn(turn, step) {
    const dto = stepDto(step);
    const page = turn.stepPages.get(step.id);
    if (page !== undefined) dto.page = page;
    return dto;
  }

  /**
   * Return one page for a device page_request. Binding and turn are checked
   * here so an old request cannot read a newer session/turn's content.
   */
  getCurrentPage({ binding, turn, page } = {}) {
    const record = this.getCurrentRecord();
    if (!record) return { ok: false, code: 'no_session' };
    const currentTurn = record.currentTurn;
    if (binding !== this.binding || turn !== currentTurn.id) {
      return {
        ok: false,
        code: 'stale_view',
        binding: this.binding,
        turn: currentTurn.id,
        pageCount: currentTurn.pageCount,
      };
    }
    const built = this.rebuildTurnPages(currentTurn);
    if (!Number.isInteger(page) || page < 0 || page >= built.pages.length) {
      return {
        ok: false,
        code: 'invalid_page',
        binding: this.binding,
        turn: currentTurn.id,
        pageCount: built.pages.length,
      };
    }
    return {
      ok: true,
      binding: this.binding,
      turn: currentTurn.id,
      pageCount: built.pages.length,
      latestPage: built.pages.length - 1,
      items: built.pages[page],
    };
  }

  // ------------------------------------------------------------------
  // Turn and step lifecycle
  // ------------------------------------------------------------------

  startTurn(record, turn) {
    const pending = record.pendingPrompts.splice(0);
    const next = makeTurn(turn);
    for (const prompt of pending) {
      if (!prompt || typeof prompt.text !== 'string' || !prompt.text) continue;
      next.promptTexts.push(prompt.text);
      if (prompt.id) next.promptIds.add(prompt.id);
    }
    record.currentTurn = next;
    this.rebuildTurnPages(next);
    if (this.currentId === record.id) this.callHook('onTurnReset');
  }

  /**
   * Resolve which turn an event belongs to.
   *
   * DSH turn numbers increase within a session. A newer turn number is allowed
   * to start a turn even if its `turn/start` event was missed; events for an
   * older turn are stale and must not repaint the transcript. Events without a
   * turn number use the current turn.
   */
  ensureTurn(record, event) {
    const turn = eventTurnNumber(event);
    if (turn === null) return true;
    const current = record.currentTurn;
    if (current.id === null) {
      this.startTurn(record, turn);
      return true;
    }
    if (turn === current.id) return true;
    if (turn < current.id) return false;
    this.startTurn(record, turn);
    return true;
  }

  handleTurnStart(record, event) {
    const current = record.currentTurn;
    const turn = eventTurnNumber(event);
    if (turn !== null) {
      if (current.id !== null && turn <= current.id) return;
      this.startTurn(record, turn);
      return;
    }
    if (current.id !== null) {
      this.startTurn(record, current.id + 1);
      return;
    }
    this.turnSequence += 1;
    this.startTurn(record, this.turnSequence);
  }

  addStep(record, step) {
    const turn = record.currentTurn;
    if (turn.stepById.has(step.id)) return turn.stepById.get(step.id);
    const oldPageCount = turn.pageCount;
    turn.steps.push(step);
    turn.stepById.set(step.id, step);
    this.rebuildTurnPages(turn);
    this.emitOps([{ op: 'upsert_step', step: this.stepDtoForTurn(turn, step) }]);
    if (turn.pageCount > oldPageCount) {
      const changedPages = [];
      for (let page = oldPageCount; page < turn.pageCount; page += 1) changedPages.push(page);
      this.emitPageMeta(record, turn, changedPages);
    }
    return step;
  }

  updateStep(record, stepId, patch) {
    const turn = record.currentTurn;
    const step = turn.stepById.get(stepId);
    if (!step) return null;
    Object.assign(step, patch);
    this.rebuildTurnPages(turn);
    this.emitOps([{ op: 'upsert_step', step: this.stepDtoForTurn(turn, step) }]);
    return step;
  }

  emitPageMeta(record, turn, changedPages) {
    if (this.currentId !== record.id || !changedPages || changedPages.length === 0) return;
    this.callHook('onViewMeta', {
      binding: this.binding,
      turn: turn.id,
      pageCount: turn.pageCount,
      latestPage: turn.pageCount > 0 ? turn.pageCount - 1 : null,
      changedPages,
    });
  }

  // ------------------------------------------------------------------
  // DSH event intake
  // ------------------------------------------------------------------

  handleAgentCreated(agent) {
    this.addAgent(agent, { select: true });
  }

  handleAgentStatus(agent, status) {
    const id = sessionIdOf(agent);
    const record = id ? this.sessions.get(id) : null;
    if (!record) return;
    const running = status === 'running';
    record.lastActivityAt = Date.now();
    if (record.running === running) return;
    record.running = running;
    if (!this.currentId && running && this.focusSessionId === undefined) {
      this.select(record.id, { select: true, initial: true });
      return;
    }
    if (this.currentId === record.id) this.emitOps([{ op: 'set_run_state', state: running ? 'running' : 'idle' }]);
  }

  handleAgentError(agent, error) {
    const id = sessionIdOf(agent);
    const record = id ? this.sessions.get(id) : null;
    if (!record) return;
    record.lastActivityAt = Date.now();
    const text = errorText(error);
    if (text) this.log.warn?.(`DSH agent error (${id}): ${text}`);
  }

  handleAgentDisposed(agent) {
    const id = sessionIdOf(agent);
    if (id) this.removeSession(id);
  }

  handleSessionDisposed(session) {
    if (session?.id) this.removeSession(session.id);
  }

  handleSessionEvent(session, event) {
    const id = session?.id;
    const record = id ? this.sessions.get(id) : null;
    if (!record || !event || typeof event.type !== 'string') return;
    record.lastActivityAt = Date.now();
    if (Number.isSafeInteger(event.seq)) record.lastSeq = event.seq;

    switch (event.type) {
      case 'turn/start':
        this.handleTurnStart(record, event);
        break;
      case 'step/start':
        this.handleStepStart(record, event);
        break;
      case 'step/end':
        this.handleStepEnd(record, event);
        break;
      case 'assistant/message':
        this.handleAssistantMessage(record, event);
        break;
      case 'tool/call':
        this.handleToolCall(record, event);
        break;
      case 'tool/result':
        this.handleToolResult(record, event);
        break;
      case 'turn/end':
        this.handleTurnEnd(record, event);
        break;
      case 'session/title':
        this.handleSessionTitle(record, event);
        break;
      case 'user/message':
        this.handleUserMessage(record, event);
        break;
      case 'agent/inbox/spliced':
        this.handleInboxSpliced(record, event);
        break;
      default:
        break;
    }
  }

  /**
   * Queue one direct user prompt for the next consuming turn.
   *
   * `agent/inbox/spliced` announces the prompt before `turn/start`, so the
   * prompt is available when the turn begins. The same message is later emitted
   * as `user/message`; id/text deduplication keeps it from being shown twice.
   */
  queuePendingPrompt(record, message) {
    const text = sanitizeText(messageText(message));
    if (!text) return false;
    const id = messageIdOf(message);
    const pending = record.pendingPrompts;
    const duplicate = pending.some((entry) => {
      if (id && entry.id === id) return true;
      return entry.text === text && (!entry.id || !id);
    });
    if (duplicate) return false;
    pending.push({ id, text });
    return true;
  }

  /** True when this direct message is already present in the active turn. */
  promptMatchesTurn(turn, id, text) {
    if (id && turn.promptIds.has(id)) return true;
    return turn.promptTexts.some((prompt) => prompt === text);
  }

  /** True when this direct message is already queued for a future turn. */
  pendingMatchesPrompt(record, id, text) {
    return record.pendingPrompts.some((entry) => {
      if (id && entry.id === id) return true;
      return entry.text === text && (!entry.id || !id);
    });
  }

  handleInboxSpliced(record, event) {
    const data = event.data ?? {};
    if (data.target !== 'next-turn' || !Array.isArray(data.inserted)) return;
    for (const inserted of data.inserted) {
      if (!inserted || inserted.role !== 'user') continue;
      if (inserted.source?.kind !== 'user') continue;
      this.queuePendingPrompt(record, inserted);
    }
  }

  handleUserMessage(record, event) {
    const direct = directUserMessage(event);
    if (!direct) return;
    if (this.focusSessionId === undefined && this.currentId !== record.id) {
      // No UI focus report has arrived yet; use the old prompt-driven fallback.
      this.select(record.id, { select: true, initial: false });
    }
    const message = event.data ?? {};
    const text = sanitizeText(messageText(message));
    if (!text) return;
    const id = messageIdOf(message);
    const turn = record.currentTurn;

    if (turn.id === null || turn.ended) {
      // The message starts (or is queued for) a later turn. turn/start will
      // consume the queued prompt; do not attach it to an already ended turn.
      this.queuePendingPrompt(record, message);
      return;
    }
    if (this.promptMatchesTurn(turn, id, text)) return;
    if (this.pendingMatchesPrompt(record, id, text)) return;
    if (turn.promptTexts.length > 0) {
      // A running turn already has its opening prompt. Additional user
      // messages are queued for the next turn instead of changing this round's
      // page layout while it is being read.
      this.queuePendingPrompt(record, message);
      return;
    }

    // Fallback when inbox/spliced was unavailable: attach the direct prompt to
    // the active turn. It is usually followed by step/start; rebuild the reset
    // so the device receives a coherent page snapshot with the prompt on top.
    turn.promptTexts.push(text);
    if (id) turn.promptIds.add(id);
    this.rebuildTurnPages(turn);
    if (this.currentId === record.id) this.callHook('onTurnReset');
  }

  handleStepStart(record, event) {
    if (!this.ensureTurn(record, event)) return;
    const turn = record.currentTurn;
    const stepKey = eventStepKey(event);
    if (turn.thinkByStep.has(stepKey)) return;
    const step = {
      id: thinkStepId(turn.id, stepKey),
      label: THINK_LABEL,
      state: 'running',
      durationMs: 0,
      startedAt: eventTime(event),
      thinkKey: stepKey,
    };
    if (turn.stepById.has(step.id)) return;
    turn.thinkByStep.set(stepKey, step.id);
    this.addStep(record, step);
  }

  handleStepEnd(record, event) {
    if (!this.ensureTurn(record, event)) return;
    const turn = record.currentTurn;
    const stepKey = eventStepKey(event);
    const stepId = turn.thinkByStep.get(stepKey);
    if (!stepId) return;
    const step = turn.stepById.get(stepId);
    if (step && step.state === 'running') {
      this.updateStep(record, stepId, {
        state: 'cancelled',
        durationMs: Math.max(0, eventTime(event) - step.startedAt),
      });
    }
    turn.thinkByStep.delete(stepKey);
  }

  handleAssistantMessage(record, event) {
    if (!this.ensureTurn(record, event)) return;
    const turn = record.currentTurn;
    const text = messageText(event.data?.message);
    turn.lastAssistantText = text;
    turn.lastAssistantHasMessage = true;

    // The "思考" row measures model generation until the assistant message is
    // emitted. Tool calls generated by the same step become separate rows.
    const stepKey = eventStepKey(event);
    const stepId = turn.thinkByStep.get(stepKey);
    if (stepId) {
      const step = turn.stepById.get(stepId);
      if (step && step.state === 'running') {
        this.updateStep(record, stepId, {
          state: 'done',
          durationMs: Math.max(0, eventTime(event) - step.startedAt),
        });
      }
      turn.thinkByStep.delete(stepKey);
    }
  }

  handleToolCall(record, event) {
    if (!this.ensureTurn(record, event)) return;
    const data = event.data ?? {};
    const callId = data.callId != null ? String(data.callId) : `seq:${event.seq ?? eventTime(event)}`;
    const toolName = typeof data.name === 'string' && data.name.trim() ? data.name.trim() : '工具';
    const description = describeToolCall(toolName, data.arguments);
    const label = toolStepLabel(toolName);
    const summary = label === COMMAND_LABEL ? toolCommandSummary(data.arguments) : null;

    record.toolCalls.set(callId, {
      callId,
      name: toolName,
      description,
      // DSH's write create result carries an empty `meta.diffs`; keep only the
      // line count from the requested content, never the content itself, so the
      // completed step can still report its additions.
      writeCreateStats: writeCreateStats(toolName, data.arguments),
      running: true,
    });
    while (record.toolCalls.size > MAX_TOOL_RECORDS) {
      const oldest = record.toolCalls.keys().next().value;
      record.toolCalls.delete(oldest);
    }

    const stepId = toolStepId(callId);
    if (!record.currentTurn.stepById.has(stepId)) {
      const step = {
        id: stepId,
        label,
        state: 'running',
        durationMs: 0,
        startedAt: eventTime(event),
      };
      if (summary) step.detail = summary;
      this.addStep(record, step);
    }
  }

  handleToolResult(record, event) {
    if (!this.ensureTurn(record, event)) return;
    const turn = record.currentTurn;
    const callId = toolResultCallId(event);
    if (callId == null) return;
    const key = String(callId);
    const tool = record.toolCalls.get(key);
    const failed = toolResultIsError(event);
    if (tool) tool.running = false;

    const stepId = toolStepId(key);
    const step = turn.stepById.get(stepId);
    if (step) {
      const patch = {};
      let changed = false;
      if (step.state === 'running') {
        patch.state = failed ? 'failed' : 'done';
        patch.durationMs = Math.max(0, eventTime(event) - step.startedAt);
        changed = true;
      }
      // Only an applied, successful file mutation may report line counts. DSH
      // exposes no stats field; derive them from the applied hunk texts. A
      // write that creates a file returns no hunk metadata in current DSH, so
      // fall back to the content line count for that explicit operation.
      if (!failed) {
        const meta = event.data?.meta;
        let diff = diffStatsFromMeta(meta);
        if (!diff && meta?.operation === 'create' && tool?.writeCreateStats) {
          diff = { ...tool.writeCreateStats };
        }
        if (diff) {
          patch.diff = diff;
          changed = true;
        }
      }
      if (changed) this.updateStep(record, stepId, patch);
    }
  }

  handleTurnEnd(record, event) {
    if (!this.ensureTurn(record, event)) return;
    const turn = record.currentTurn;
    if (turn.ended) return;
    const now = eventTime(event);
    const ended = [];
    for (const step of turn.steps) {
      if (step.state === 'running') {
        step.state = 'cancelled';
        step.durationMs = Math.max(0, now - step.startedAt);
        ended.push(step);
      }
    }
    turn.thinkByStep.clear();
    if (ended.length > 0) {
      this.rebuildTurnPages(turn);
      this.emitOps(ended.map((step) => ({ op: 'upsert_step', step: this.stepDtoForTurn(turn, step) })));
    }

    const kind = turnEndReasonKind(event);
    if (kind === 'completed' && turn.lastAssistantHasMessage) {
      const text = sanitizeText(turn.lastAssistantText);
      if (text) {
        const oldPageCount = turn.pageCount;
        turn.finalAnswer = { turn: turn.id, text };
        this.rebuildTurnPages(turn);
        if (turn.pageCount > oldPageCount) {
          const changedPages = [];
          for (let page = oldPageCount; page < turn.pageCount; page += 1) changedPages.push(page);
          this.emitPageMeta(record, turn, changedPages);
        }
      }
    }
    turn.ended = true;
  }

  handleSessionTitle(record, event) {
    const title = event.data?.title;
    if (typeof title !== 'string' || !title.trim()) return;
    record.title = boundedText(oneLine(sanitizeText(title), SESSION_TITLE_MAX), SESSION_TITLE_MAX).text;
    if (this.currentId === record.id) this.emitOps([{ op: 'set_title', title: record.title }]);
  }

  emitOps(ops) {
    if (!ops || ops.length === 0) return;
    if (this.currentId !== null) this.callHook('onOps', ops);
  }

  callHook(name, ...args) {
    const callback = this.hooks[name];
    if (typeof callback !== 'function') return;
    try {
      callback(...args);
    } catch (error) {
      this.log.warn?.(`view hook ${name} failed: ${String(error?.message ?? error)}`);
    }
  }

  // ------------------------------------------------------------------
  // Approval support
  // ------------------------------------------------------------------

  /**
   * Find the tool call behind an approval and return either a complete
   * approval description or a reason it must stay on the desktop.
   */
  getApprovalContext(sessionId, callId, toolName) {
    const record = sessionId ? this.sessions.get(sessionId) : null;
    if (!record) return { ok: false, reason: 'session_not_mirrored' };
    let tool = null;
    if (callId != null) {
      tool = record.toolCalls.get(String(callId)) ?? null;
      if (!tool) return { ok: false, reason: 'tool_call_not_found' };
    } else {
      const candidates = [...record.toolCalls.values()].filter((entry) => entry.running && entry.name === toolName);
      if (candidates.length === 1) tool = candidates[0];
    }

    if (!tool) return { ok: false, reason: 'missing_tool_context' };
    if (!tool.description.complete) return { ok: false, reason: 'tool_context_incomplete' };
    return {
      ok: true,
      tool: tool.name || toolName || '工具',
      text: tool.description.approvalText || '',
      cwd: tool.description.cwd ?? record.cwd,
      complete: true,
      hasCommand: tool.description.isCommand,
    };
  }
}
