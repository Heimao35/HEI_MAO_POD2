import { createHash, randomBytes } from 'node:crypto';
import {
  cwdFromSession,
  describeToolCall,
  directUserMessage,
  messageText,
  resultTextForItem,
  titleFromSession,
  toolResultCallId,
  toolResultIsError,
  turnEndReasonKind,
} from './timeline.js';
import { boundedText, errorText, oneLine, sanitizeText } from './text.js';

const ITEM_TEXT_MAX = 900;
const ITEM_TITLE_MAX = 96;
const ITEM_RESULT_MAX = 256;
const SESSION_TITLE_MAX = 160;
const DEFAULT_MAX_ITEMS = 40;
const MAX_TOOL_RECORDS = 96;

function sessionIdOf(agent) {
  return agent?.session?.id ?? agent?.id ?? null;
}

function safeSeq(session) {
  return Number.isSafeInteger(session?.seq) ? session.seq : 0;
}

function contentHasAttachment(content) {
  return Array.isArray(content) && content.some((block) => block
    && typeof block === 'object'
    && (block.type === 'image' || block.type === 'image_url' || block.type === 'file'));
}

function toolItemId(callId) {
  const raw = `tool:${callId}`;
  if (Buffer.byteLength(raw, 'utf8') <= 96) return raw;
  return `tool:${createHash('sha256').update(String(callId), 'utf8').digest('hex').slice(0, 32)}`;
}

/**
 * In-memory view of live root DSH sessions.
 *
 * The mirror does not persist session content. It keeps a bounded timeline per
 * root session and only the currently selected session is published to the
 * bridge. When the DSH Client half reports a focused session, that selection
 * is authoritative: prompts, background activity and agent status never move
 * the view away from it. Before the first focus report (for example in a
 * headless DSH process), selection falls back to the root session that most
 * recently received a human prompt.
 */
export class SessionMirror {
  constructor({
    maxItems = DEFAULT_MAX_ITEMS,
    getTitle = () => null,
    log = () => {},
    hooks = {},
  } = {}) {
    this.maxItems = maxItems;
    this.getTitle = getTitle;
    this.log = log;
    this.hooks = hooks;
    this.sessions = new Map();
    this.currentId = null;
    this.binding = null;
    this.noticeCounter = 0;
    // undefined means no UI focus report yet (fallback selection applies);
    // null means the UI reports that no session is focused.
    this.focusSessionId = undefined;
  }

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
        items: [],
        itemById: new Map(),
        toolCalls: new Map(),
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
      return { session: null, binding: null, runState: 'idle', items: [] };
    }
    return {
      session: { title: record.title },
      binding: this.binding,
      runState: record.running ? 'running' : 'idle',
      items: record.items.map((item) => ({ ...item })),
    };
  }

  // ------------------------------------------------------------------
  // Event handlers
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
    const text = errorText(error);
    if (!text) return;
    this.addItem(record, {
      id: this.nextNoticeId(record),
      kind: 'notice',
      title: '错误',
      text: boundedText(text, ITEM_TEXT_MAX).text,
    });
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
      case 'user/message':
        this.handleUserMessage(record, event);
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
      default:
        break;
    }
  }

  handleUserMessage(record, event) {
    const direct = directUserMessage(event);
    if (!direct) return;
    let text = messageText(event.data);
    if (!text && contentHasAttachment(event.data?.content)) text = '[图片或附件]';
    if (text) {
      this.addItem(record, {
        id: `user:${event.seq ?? this.nextNoticeId(record)}`,
        kind: 'user',
        title: '用户',
        text: boundedText(text, ITEM_TEXT_MAX).text,
      });
    }
    if (this.focusSessionId === undefined && this.currentId !== record.id) {
      // No UI focus report has arrived yet; use the old prompt-driven fallback.
      // The item is already stored on the target session, so the following
      // reset includes it.
      this.select(record.id, { select: true, initial: false });
    }
  }

  handleAssistantMessage(record, event) {
    const text = messageText(event.data?.message);
    if (!text) return;
    this.addItem(record, {
      id: `assistant:${event.seq ?? this.nextNoticeId(record)}`,
      kind: 'assistant',
      title: 'DSH',
      text: boundedText(text, ITEM_TEXT_MAX).text,
    });
  }

  handleSessionTitle(record, event) {
    const title = event.data?.title;
    if (typeof title !== 'string' || !title.trim()) return;
    record.title = boundedText(oneLine(sanitizeText(title), SESSION_TITLE_MAX), SESSION_TITLE_MAX).text;
    if (this.currentId === record.id) this.emitOps([{ op: 'set_title', title: record.title }]);
  }

  handleToolCall(record, event) {
    const data = event.data ?? {};
    const callId = data.callId != null ? String(data.callId) : `seq:${event.seq ?? this.nextNoticeId(record)}`;
    const toolName = typeof data.name === 'string' && data.name.trim() ? data.name.trim() : '工具';
    const description = describeToolCall(toolName, data.arguments);
    const itemId = toolItemId(callId);
    const item = {
      id: itemId,
      kind: 'command',
      title: boundedText(oneLine(sanitizeText(toolName), ITEM_TITLE_MAX), ITEM_TITLE_MAX).text,
      text: boundedText(description.text || '（无参数）', ITEM_TEXT_MAX).text,
      state: 'running',
    };
    const existingItem = record.itemById.get(itemId);
    if (existingItem) Object.assign(existingItem, item);
    else this.addItem(record, item);

    record.toolCalls.set(callId, {
      callId,
      name: toolName,
      description,
      itemId,
      running: true,
    });
    while (record.toolCalls.size > MAX_TOOL_RECORDS) {
      const oldest = record.toolCalls.keys().next().value;
      record.toolCalls.delete(oldest);
    }
    if (this.currentId === record.id && existingItem) this.emitOps([{ op: 'upsert_item', item: { ...existingItem } }]);
  }

  handleToolResult(record, event) {
    const callId = toolResultCallId(event);
    if (callId == null) return;
    const key = String(callId);
    const tool = record.toolCalls.get(key);
    const failed = toolResultIsError(event);
    const result = resultTextForItem(event, failed);
    if (tool) {
      tool.running = false;
      const item = record.itemById.get(tool.itemId);
      if (item) {
        item.state = failed ? 'failed' : 'done';
        if (result) item.result = boundedText(result, ITEM_RESULT_MAX).text;
        else delete item.result;
        if (this.currentId === record.id) this.emitOps([{ op: 'upsert_item', item: { ...item } }]);
      }
    }
  }

  handleTurnEnd(record, event) {
    const kind = turnEndReasonKind(event);
    if (kind === 'completed') return;
    const updated = [];
    for (const item of record.items) {
      if (item.kind === 'command' && item.state === 'running') {
        item.state = 'cancelled';
        updated.push({ op: 'upsert_item', item: { ...item } });
      }
    }
    if (this.currentId === record.id && updated.length > 0) this.emitOps(updated);
  }

  // ------------------------------------------------------------------
  // View maintenance
  // ------------------------------------------------------------------

  addItem(record, item) {
    const existing = record.itemById.get(item.id);
    const ops = [];
    if (existing) {
      Object.assign(existing, item);
      ops.push({ op: 'upsert_item', item: { ...existing } });
    } else {
      record.items.push(item);
      record.itemById.set(item.id, item);
      if (record.items.length > this.maxItems) {
        const removed = record.items.shift();
        if (removed) {
          record.itemById.delete(removed.id);
          ops.push({ op: 'remove_item', id: removed.id });
        }
      }
      ops.push({ op: 'upsert_item', item: { ...item } });
    }
    if (this.currentId === record.id) this.emitOps(ops);
    return existing ?? item;
  }

  addNotice(record, text) {
    this.addItem(record, {
      id: this.nextNoticeId(record),
      kind: 'notice',
      title: '状态',
      text: boundedText(text, ITEM_TEXT_MAX).text,
    });
  }

  nextNoticeId() {
    this.noticeCounter += 1;
    return `notice:${this.noticeCounter}`;
  }

  emitOps(ops) {
    if (!ops || ops.length === 0) return;
    this.callHook('onOps', ops);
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
