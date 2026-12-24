import http from 'node:http';
import { isIPv4 } from 'node:net';
import os from 'node:os';

function lanAddresses() {
  const result = [];
  for (const entries of Object.values(os.networkInterfaces())) {
    for (const entry of entries ?? []) {
      if (entry && entry.family === 'IPv4' && !entry.internal) result.push(entry.address);
    }
  }
  return [...new Set(result)];
}

function json(res, status, value, extraHeaders = {}) {
  const body = Buffer.from(JSON.stringify(value), 'utf8');
  res.writeHead(status, {
    'Content-Type': 'application/json; charset=utf-8',
    'Content-Length': body.length,
    'Cache-Control': 'no-store',
    'X-Content-Type-Options': 'nosniff',
    ...extraHeaders,
  });
  res.end(body);
}

function renderAdminHtml(token) {
  return `<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>DSH Device Bridge</title>
<style>
:root { color-scheme: dark; font-family: system-ui, "Segoe UI", "Microsoft YaHei", sans-serif; }
body { margin: 0; padding: 28px; background: #111317; color: #e8eaed; }
main { max-width: 980px; margin: 0 auto; }
h1 { font-size: 22px; margin: 0 0 4px; font-weight: 600; }
.sub { color: #8f98a6; margin-bottom: 16px; }
.warning { background: #3a2a18; border: 1px solid #7a4d1f; color: #ffd7a8; border-radius: 10px; padding: 12px 14px; margin-bottom: 20px; line-height: 1.5; }
.cards { display: grid; grid-template-columns: repeat(auto-fit, minmax(280px, 1fr)); gap: 16px; }
.card { background: #1a1d23; border: 1px solid #2b3039; border-radius: 12px; padding: 18px; }
.card h2 { font-size: 14px; color: #aeb7c4; margin: 0 0 12px; font-weight: 600; }
.row { display: flex; justify-content: space-between; gap: 16px; padding: 7px 0; border-bottom: 1px solid #252a32; }
.row:last-child { border-bottom: 0; }
.label { color: #8f98a6; }
.value { text-align: right; overflow-wrap: anywhere; }
.device-list { display: flex; flex-direction: column; gap: 10px; margin-top: 8px; }
.device-item { border: 1px solid #2b3039; border-radius: 10px; padding: 12px; background: #15181d; }
.device-head { display: flex; justify-content: space-between; align-items: flex-start; gap: 12px; }
.device-name { font-weight: 600; overflow-wrap: anywhere; }
.device-meta { color: #8f98a6; font-size: 12px; margin-top: 4px; line-height: 1.45; overflow-wrap: anywhere; }
.device-note { color: #ffd7a8; font-size: 12px; margin-top: 6px; }
.badge { color: #9cd67a; font-size: 12px; white-space: nowrap; }
.badge.warn { color: #ffd7a8; }
.badge.bad { color: #ffb4ab; }
button { background: #e8eaed; color: #111317; border: 0; border-radius: 8px; padding: 9px 13px; font-weight: 600; cursor: pointer; margin: 8px 8px 0 0; }
button:disabled { opacity: .4; cursor: default; }
button.danger { background: #f2b8b5; }
button.plain { background: transparent; color: #e8eaed; border: 1px solid #3a404b; }
button.small { padding: 6px 10px; margin: 8px 0 0; font-size: 12px; }
.error { color: #ffb4ab; min-height: 20px; margin-top: 12px; line-height: 1.5; }
.muted { color: #8f98a6; line-height: 1.5; }
.manual { display: flex; flex-wrap: wrap; align-items: center; gap: 8px; margin-top: 10px; }
.manual input { background: #111317; color: #e8eaed; border: 1px solid #3a404b; border-radius: 8px; padding: 8px 10px; min-width: 220px; flex: 1; }
.manual button { margin: 0; }
.hint { color: #8f98a6; font-size: 12px; margin-top: 8px; line-height: 1.45; }
</style>
</head>
<body>
<main>
  <h1>DSH Device Bridge</h1>
  <div class="sub">简单模式：电脑搜索设备、发起配对并自动重连</div>
  <div class="warning">未加密连接：本插件不开 TLS，也不安装证书。设备在 DSH 监控模式下监听 UDP 47320（发现）和 TCP 47321（连接）；所有会话内容和审批决定都明文传输。配对弹窗由设备屏幕上的用户确认，不能作为安全边界。仅用于受信任的家庭局域网，不要把设备的 47321 端口转发到互联网。</div>
  <div class="cards">
    <section class="card">
      <h2>当前镜像会话</h2>
      <div id="session"></div>
    </section>
    <section class="card">
      <h2>已配对设备</h2>
      <div id="device"></div>
      <button id="unpair" class="danger" disabled>解除配对</button>
      <button id="revoke" class="plain" disabled>仅删除本机记录</button>
      <div class="hint">远程解除配对需要设备已连接 Wi-Fi、处于 DSH 监控模式，并且屏幕点亮、未锁屏。电脑会向设备发送 unpair；只有设备返回成功后才删除本机配对记录。设备离线时解除会失败，本机记录会保留。若使用“仅删除本机记录”，设备仍保留旧 token，之后新配对会被设备以 already_paired 拒绝，需要先在设备上解除配对或清空 NVS。</div>
    </section>
    <section class="card">
      <h2>搜索设备</h2>
      <div id="discovery"></div>
      <div id="devices"></div>
      <button id="search">搜索设备</button>
      <div class="manual">
        <input id="manual-host" type="text" inputmode="decimal" placeholder="设备 IP，例如 192.168.1.50">
        <button id="probe">按 IP 搜索</button>
      </div>
      <div class="hint">如果广播搜索找不到设备，可在设备屏幕上查看 IP 后按 IP 搜索；设备仍需处于 DSH 监控模式并允许被搜索。</div>
    </section>
    <section class="card">
      <h2>电脑信息</h2>
      <div id="computer"></div>
    </section>
  </div>
  <div id="message" class="error"></div>
</main>
<script>
const adminToken = ${JSON.stringify(token)};
const $ = (id) => document.getElementById(id);
let lastState = null;
let searching = false;
let unpairing = false;
let autoSearchDone = false;
function row(label, value) {
  const wrap = document.createElement('div');
  wrap.className = 'row';
  const left = document.createElement('span');
  left.className = 'label';
  left.textContent = label;
  const right = document.createElement('span');
  right.className = 'value';
  right.textContent = value == null || value === '' ? '—' : String(value);
  wrap.append(left, right);
  return wrap;
}
function statusLabel(status) {
  switch (status) {
    case 'connected': return '已连接';
    case 'searching': return '搜索设备中（自动重连）';
    case 'connecting': return '正在连接';
    case 'pairing': return '正在配对';
    case 'needs_repair': return '需要重新配对';
    case 'unpaired': return '未配对';
    default: return String(status || '—');
  }
}
function formatTime(value) {
  if (!value) return '—';
  const date = new Date(value);
  return Number.isNaN(date.getTime()) ? '—' : date.toLocaleString();
}
function renderDevice(device) {
  $('device').replaceChildren();
  if (device.paired) {
    $('device').append(row('名称', device.info.name));
    $('device').append(row('设备 ID', device.info.id));
    $('device').append(row('地址', device.info.host + ':' + device.info.port));
    $('device').append(row('状态', statusLabel(device.status)));
    $('device').append(row('配对时间', formatTime(device.info.pairedAt)));
    if (device.needsRepair) {
      $('device').append(row('处理', '请先在设备上解除配对，再重新配对'));
    }
    if (lastState?.unpairInProgress) {
      $('device').append(row('解除配对', '正在等待设备确认……'));
    }
  } else {
    $('device').append(row('状态', '尚未配对'));
    $('device').append(row('提示', '设备进入 DSH 监控模式并保持亮屏后，点击“搜索设备”'));
  }
  const busy = !!lastState?.pairingInProgress || !!lastState?.unpairInProgress || unpairing;
  $('unpair').disabled = !device.paired || busy;
  $('unpair').textContent = (unpairing || !!lastState?.unpairInProgress) ? '解除中…' : '解除配对';
  $('revoke').disabled = !device.paired || busy;
}
function renderDeviceList(state) {
  $('discovery').replaceChildren();
  $('discovery').append(row('本机名称', state.pcName));
  $('discovery').append(row('发现端口', 'UDP ' + state.network.discoveryPort));
  $('discovery').append(row('上次搜索', formatTime(state.discovery.lastScanAt)));
  $('devices').replaceChildren();
  if (state.pairingInProgress) {
    const wait = document.createElement('div');
    wait.className = 'muted';
    wait.textContent = '等待设备 ' + state.pairingInProgress.deviceName + ' 屏幕上的配对确认……';
    $('devices').append(wait);
    return;
  }
  if (!state.discovered || state.discovered.length === 0) {
    const empty = document.createElement('div');
    empty.className = 'muted';
    empty.textContent = state.device.paired
      ? '未发现已配对设备。请确认设备已连接 Wi-Fi、进入 DSH 监控模式并保持屏幕点亮未锁屏。'
      : '没有发现设备。请确认设备已连接 Wi-Fi、进入 DSH 监控模式并保持屏幕点亮未锁屏，然后点击“搜索设备”。';
    $('devices').append(empty);
    return;
  }
  const list = document.createElement('div');
  list.className = 'device-list';
  for (const device of state.discovered) {
    const item = document.createElement('div');
    item.className = 'device-item';
    const head = document.createElement('div');
    head.className = 'device-head';
    const name = document.createElement('div');
    name.className = 'device-name';
    name.textContent = device.deviceName;
    const badge = document.createElement('span');
    if (device.isLocalDevice && device.paired) {
      badge.className = 'badge';
      badge.textContent = '本机已配对';
    } else if (device.isLocalDevice && !device.paired) {
      badge.className = 'badge bad';
      badge.textContent = '本机记录已失效';
    } else if (device.paired) {
      badge.className = 'badge bad';
      badge.textContent = '已被其他电脑配对';
    } else if (device.pairingOpen) {
      badge.className = 'badge';
      badge.textContent = '可配对';
    } else {
      badge.className = 'badge warn';
      badge.textContent = '暂不可配对';
    }
    head.append(name, badge);
    const meta = document.createElement('div');
    meta.className = 'device-meta';
    meta.textContent = device.host + ':' + device.tcpPort + ' · ' + device.deviceId;
    item.append(head, meta);
    if (!device.paired && !device.pairingOpen) {
      const note = document.createElement('div');
      note.className = 'device-note';
      note.textContent = '设备当前未显示可配对确认（可能不在 DSH 监控页面、已经熄屏或锁屏）。';
      item.append(note);
    } else if (device.pairingOpen && state.pairingInProgress) {
      const note = document.createElement('div');
      note.className = 'device-note';
      note.textContent = '等待设备确认另一个配对请求。';
      item.append(note);
    }
    if (device.canPair) {
      const pair = document.createElement('button');
      pair.className = 'small';
      pair.textContent = '配对';
      pair.addEventListener('click', async () => {
        pair.disabled = true;
        try {
          const next = await api('api/pair', { method: 'POST', body: JSON.stringify({ deviceId: device.deviceId }) });
          lastState = next;
          render(next);
        } catch (error) {
          $('message').textContent = String(error.message || error);
        }
      });
      item.append(pair);
    }
    list.append(item);
  }
  $('devices').append(list);
}
function render(state) {
  lastState = state;
  $('session').replaceChildren();
  if (state.session) {
    $('session').append(row('标题', state.session.title));
    $('session').append(row('状态', state.runState === 'running' ? '运行中' : '空闲'));
  } else {
    $('session').append(row('状态', '电脑端当前没有活动会话'));
  }
  const focusKnown = !!(state.focus && state.focus.known);
  $('session').append(row('选择来源', focusKnown
    ? (state.focus.sessionId ? 'DSH 界面当前选中的会话' : 'DSH 界面未选中会话')
    : '尚无 DSH 界面报告（回退选择）'));
  renderDevice(state.device);
  renderDeviceList(state);
  $('computer').replaceChildren();
  $('computer').append(row('本机名称', state.pcName));
  $('computer').append(row('局域网地址', state.network.addresses.length ? state.network.addresses.join(', ') : '未发现非回环 IPv4 地址'));
  $('computer').append(row('发现端口', 'UDP ' + state.network.discoveryPort));
  $('computer').append(row('连接方式', '电脑主动连接设备；本机不监听设备端口'));
  const networkBusy = !!state.pairingInProgress || !!state.unpairInProgress || unpairing;
  $('search').disabled = searching || networkBusy;
  $('search').textContent = searching ? '搜索中…' : '搜索设备';
  $('probe').disabled = searching || networkBusy;
  $('manual-host').disabled = searching || networkBusy;

  const notes = [];
  if (state.device.error) notes.push('设备连接：' + state.device.error);
  if (state.device.needsRepair) notes.push('本机配对已失效：请先在设备上解除配对，再重新配对。');
  if (state.lastPairError) notes.push('上次配对失败：' + state.lastPairError);
  if (state.lastUnpairError) notes.push('上次解除配对失败：' + state.lastUnpairError);
  if (state.discovery.error) notes.push('搜索失败：' + state.discovery.error);
  if (state.pairingInProgress) notes.push('请在设备屏幕上点击“同意”完成配对。');
  if (state.unpairInProgress || unpairing) notes.push('正在向设备确认解除配对……');
  if (searching) notes.push('正在搜索局域网设备……');
  $('message').textContent = notes.join(' ');
}
async function api(path, options) {
  const response = await fetch(path, {
    cache: 'no-store',
    ...options,
    headers: {
      'content-type': 'application/json',
      'x-admin-token': adminToken,
      ...(options && options.headers ? options.headers : {}),
    },
  });
  const data = await response.json().catch(() => ({}));
  if (!response.ok) throw new Error(data.message || data.error || ('HTTP ' + response.status));
  return data;
}
async function refresh() {
  try {
    const state = await api('api/state');
    render(state);
    return state;
  } catch (error) {
    $('message').textContent = String(error.message || error);
    return null;
  }
}
async function search(host) {
  if (searching) return;
  searching = true;
  if (lastState) render(lastState);
  try {
    const body = host ? JSON.stringify({ host }) : '{}';
    const state = await api('api/discover', { method: 'POST', body });
    searching = false;
    render(state);
  } catch (error) {
    searching = false;
    if (lastState) render(lastState);
    $('message').textContent = String(error.message || error);
  }
}
$('search').addEventListener('click', () => search());
$('probe').addEventListener('click', () => {
  const host = $('manual-host').value.trim();
  if (!host) {
    $('message').textContent = '请输入设备 IP。';
    return;
  }
  search(host);
});
$('unpair').addEventListener('click', async () => {
  if (unpairing) return;
  if (!confirm('解除配对前请确认：设备已连接 Wi-Fi、处于 DSH 监控模式，并且屏幕点亮、未锁屏。电脑会向设备发送 unpair；只有设备确认成功后才删除本机配对记录。继续？')) return;
  unpairing = true;
  if (lastState) render(lastState);
  try {
    const state = await api('api/unpair', { method: 'POST', body: '{}' });
    unpairing = false;
    render(state);
  } catch (error) {
    unpairing = false;
    if (lastState) render(lastState);
    $('message').textContent = '解除配对失败：' + String(error.message || error);
  }
});
$('revoke').addEventListener('click', async () => {
  if (!confirm('此操作只删除本机配对记录，不会通知设备。设备仍会保留旧 token；之后新配对会被设备以 already_paired 拒绝，并需要在设备上解除配对或清空 NVS 后才能重新配对。继续？')) return;
  try {
    const state = await api('api/revoke', { method: 'POST', body: '{}' });
    render(state);
  } catch (error) {
    $('message').textContent = String(error.message || error);
  }
});
(async () => {
  const state = await refresh();
  if (!autoSearchDone && state && !state.device.paired && !state.pairingInProgress && !state.unpairInProgress) {
    autoSearchDone = true;
    await search();
  }
})();
setInterval(refresh, 2000);
</script>
</body>
</html>`;
}

/**
 * Loopback-only administration UI.
 *
 * The URL contains a random token. Every API request also carries that token
 * in a header, and mutating endpoints require JSON + POST. Binding remains
 * 127.0.0.1, so this UI never reaches the LAN.
 */
export class AdminServer {
  constructor({ port = 47_322, token, bridge, log = console }) {
    this.requestedPort = port;
    this.port = port;
    this.token = token;
    this.bridge = bridge;
    this.log = log;
    this.server = null;
    this.adminUrl = null;
    this.sockets = new Set();
  }

  async start() {
    let lastError;
    for (let attempt = 0; attempt < 20; attempt += 1) {
      const port = this.requestedPort === 0 ? 0 : this.requestedPort + attempt;
      try {
        this.server = http.createServer((request, response) => this.handle(request, response));
        this.sockets = new Set();
        this.server.on('connection', (socket) => {
          this.sockets.add(socket);
          socket.on('close', () => this.sockets.delete(socket));
        });
        await new Promise((resolve, reject) => {
          const onError = (error) => reject(error);
          this.server.once('error', onError);
          this.server.listen(port, '127.0.0.1', () => {
            this.server.off('error', onError);
            resolve();
          });
        });
        const address = this.server.address();
        this.port = typeof address === 'object' && address ? address.port : port;
        this.adminUrl = `http://127.0.0.1:${this.port}/${this.token}/`;
        return this.adminUrl;
      } catch (error) {
        lastError = error;
        if (this.server) {
          try { this.server.close(); } catch { /* ignore */ }
          this.server = null;
        }
        if (error?.code !== 'EADDRINUSE') break;
      }
    }
    throw lastError ?? new Error('could not bind admin server');
  }

  async stop() {
    for (const socket of this.sockets) {
      try { socket.destroy(); } catch { /* ignore */ }
    }
    this.sockets.clear();
    const server = this.server;
    this.server = null;
    if (server) await new Promise((resolve) => server.close(() => resolve()));
  }

  async readBody(request) {
    let bytes = 0;
    const chunks = [];
    for await (const chunk of request) {
      bytes += chunk.length;
      if (bytes > 8192) throw Object.assign(new Error('request body is too large'), { code: 'too_large' });
      chunks.push(chunk);
    }
    return Buffer.concat(chunks).toString('utf8');
  }

  async handle(request, response) {
    const base = `/${this.token}`;
    let url;
    try {
      url = new URL(request.url ?? '/', 'http://127.0.0.1');
    } catch {
      response.writeHead(400);
      response.end();
      return;
    }
    const pathname = url.pathname;
    if (pathname !== base && pathname !== `${base}/` && !pathname.startsWith(`${base}/`)) {
      response.writeHead(404);
      response.end();
      return;
    }
    const baseHeaders = {
      'Cache-Control': 'no-store',
      'X-Content-Type-Options': 'nosniff',
      'Referrer-Policy': 'no-referrer',
    };
    if (pathname === base) {
      response.writeHead(302, { Location: `${base}/`, ...baseHeaders });
      response.end();
      return;
    }
    if (pathname === `${base}/`) {
      if (request.method !== 'GET' && request.method !== 'HEAD') {
        json(response, 405, { error: 'method_not_allowed' });
        return;
      }
      const body = renderAdminHtml(this.token);
      response.writeHead(200, {
        'Content-Type': 'text/html; charset=utf-8',
        'Content-Length': Buffer.byteLength(body),
        'Content-Security-Policy': "default-src 'self'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; connect-src 'self'; base-uri 'none'; form-action 'none'; frame-ancestors 'none'",
        ...baseHeaders,
      });
      response.end(request.method === 'HEAD' ? undefined : body);
      return;
    }

    const subpath = pathname.slice(`${base}/`.length);
    if (!subpath.startsWith('api/')) {
      response.writeHead(404);
      response.end();
      return;
    }
    let bodyText = '';
    if (request.method === 'POST') {
      const headerToken = request.headers['x-admin-token'];
      if (typeof headerToken !== 'string' || headerToken !== this.token) {
        json(response, 403, { error: 'forbidden' });
        return;
      }
      try {
        bodyText = await this.readBody(request);
      } catch (error) {
        if (error?.code === 'too_large') {
          json(response, 413, { error: 'too_large' });
          return;
        }
        throw error;
      }
    }
    try {
      if (subpath === 'api/state' && request.method === 'GET') {
        json(response, 200, this.state());
        return;
      }
      if (subpath === 'api/discover' && request.method === 'POST') {
        let body = {};
        try {
          body = bodyText === '' ? {} : JSON.parse(bodyText);
        } catch {
          json(response, 400, { error: 'invalid_json' });
          return;
        }
        if (!body || typeof body !== 'object' || Array.isArray(body)) {
          json(response, 400, { error: 'invalid_body' });
          return;
        }
        if (body.host !== undefined && (typeof body.host !== 'string' || !isIPv4(body.host))) {
          json(response, 400, { error: 'invalid_host', message: '设备 IP 必须是 IPv4 地址' });
          return;
        }
        await this.bridge.searchDevices(body.host ? { host: body.host } : {});
        json(response, 200, this.state());
        return;
      }
      if (subpath === 'api/pair' && request.method === 'POST') {
        let body;
        try {
          body = bodyText === '' ? {} : JSON.parse(bodyText);
        } catch {
          json(response, 400, { error: 'invalid_json' });
          return;
        }
        if (!body || typeof body !== 'object' || Array.isArray(body) || typeof body.deviceId !== 'string') {
          json(response, 400, { error: 'invalid_device_id' });
          return;
        }
        try {
          const job = this.bridge.startPairing(body.deviceId);
          json(response, 202, { ...this.state(), pairingInProgress: job });
        } catch (error) {
          this.handleBridgeError(response, error);
        }
        return;
      }
      if (subpath === 'api/unpair' && request.method === 'POST') {
        try {
          await this.bridge.unpairDevice();
          json(response, 200, this.state());
        } catch (error) {
          this.handleBridgeError(response, error);
        }
        return;
      }
      if (subpath === 'api/revoke' && request.method === 'POST') {
        try {
          this.bridge.revokeDevice();
          json(response, 200, this.state());
        } catch (error) {
          this.handleBridgeError(response, error);
        }
        return;
      }
      json(response, 404, { error: 'not_found' });
    } catch (error) {
      this.log.warn?.(`admin request failed: ${String(error?.message ?? error)}`);
      json(response, 500, { error: 'internal_error', message: 'request failed' });
    }
  }

  handleBridgeError(response, error) {
    const code = typeof error?.code === 'string' ? error.code : 'request_failed';
    const statusByCode = {
      closed: 503,
      device_not_found: 404,
      unpair_timeout: 504,
      connect_timeout: 504,
      connect_failed: 502,
      connection_closed: 502,
      unsupported_type: 501,
      unsupported_protocol: 501,
      auth_required: 501,
      internal: 502,
      protocol_error: 502,
      invalid_frame_length: 502,
      invalid_json: 502,
      invalid_message: 502,
      unexpected_message: 502,
      send_failed: 502,
    };
    const status = statusByCode[code] ?? 409;
    json(response, status, { error: code, message: String(error?.message ?? error) });
  }

  state() {
    const state = this.bridge.adminState();
    state.network = {
      discoveryPort: this.bridge.discoveryPort,
      addresses: lanAddresses(),
    };
    return state;
  }
}
