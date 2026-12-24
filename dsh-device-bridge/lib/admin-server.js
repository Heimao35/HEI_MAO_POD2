import http from 'node:http';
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
.code { font-family: ui-monospace, SFMono-Regular, Consolas, monospace; font-size: 22px; letter-spacing: 1px; color: #fff; margin: 8px 0; }
button { background: #e8eaed; color: #111317; border: 0; border-radius: 8px; padding: 9px 13px; font-weight: 600; cursor: pointer; margin: 8px 8px 0 0; }
button:disabled { opacity: .4; cursor: default; }
button.danger { background: #f2b8b5; }
.error { color: #ffb4ab; min-height: 20px; margin-top: 12px; }
.ok { color: #9cd67a; }
.muted { color: #8f98a6; }
</style>
</head>
<body>
<main>
  <h1>DSH Device Bridge</h1>
  <div class="sub">简单模式：局域网设备的显示数据与审批入口</div>
  <div class="warning">未加密连接：本插件使用明文 TCP，没有 TLS、证书或防篡改校验。仅用于受信任的家庭局域网，不要通过路由器把 47321 端口转发到互联网。任何能访问该端口的人都能看到会话内容，并可能伪造审批或停止请求。</div>
  <div class="cards">
    <section class="card">
      <h2>当前镜像会话</h2>
      <div id="session"></div>
    </section>
    <section class="card">
      <h2>设备连接</h2>
      <div id="device"></div>
    </section>
    <section class="card">
      <h2>配对</h2>
      <div id="pairing"></div>
      <button id="new-code">生成新的配对码</button>
      <button id="revoke" class="danger">撤销设备并重新生成配对码</button>
    </section>
    <section class="card">
      <h2>连接地址</h2>
      <div id="server"></div>
    </section>
  </div>
  <div id="message" class="error"></div>
</main>
<script>
const adminToken = ${JSON.stringify(token)};
const $ = (id) => document.getElementById(id);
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
function render(state) {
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
  $('device').replaceChildren();
  $('device').append(row('已配对', state.device.paired ? state.device.info?.name : '否'));
  $('device').append(row('在线', state.device.connected ? '是' : '否'));
  if (state.device.connected) {
    $('device').append(row('设备 ID', state.device.info?.id));
    $('device').append(row('审批接管', '设备在线时由设备审批；电脑端弹窗被抑制'));
  }
  $('pairing').replaceChildren();
  if (state.pairing) {
    const code = document.createElement('div');
    code.className = 'code';
    code.textContent = state.pairing.code;
    $('pairing').append(code);
    $('pairing').append(row('有效期至', new Date(state.pairing.expiresAt).toLocaleString()));
  } else {
    $('pairing').append(row('一次性配对码', state.device.paired ? '设备已配对' : '无有效配对码'));
  }
  $('new-code').disabled = state.device.paired;
  $('revoke').disabled = !state.device.paired;
  $('server').replaceChildren();
  $('server').append(row('监听端口', state.network.port));
  $('server').append(row('局域网地址', state.network.addresses.length ? state.network.addresses.join(', ') : '未发现非回环 IPv4 地址'));
  $('server').append(row('传输', 'TCP · 明文 · 无证书'));
  if (state.serverError) $('message').textContent = '设备服务器未启动：' + state.serverError;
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
    $('message').textContent = '';
    render(state);
  } catch (error) {
    $('message').textContent = String(error.message || error);
  }
}
$('new-code').addEventListener('click', async () => {
  try { await api('api/pairing/new', { method: 'POST', body: '{}' }); await refresh(); }
  catch (error) { $('message').textContent = String(error.message || error); }
});
$('revoke').addEventListener('click', async () => {
  if (!confirm('撤销后，已配对设备会立即断开，需要重新输入新的配对码。继续？')) return;
  try { await api('api/revoke', { method: 'POST', body: '{}' }); await refresh(); }
  catch (error) { $('message').textContent = String(error.message || error); }
});
refresh();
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
    if (request.method === 'POST') {
      const headerToken = request.headers['x-admin-token'];
      if (typeof headerToken !== 'string' || headerToken !== this.token) {
        json(response, 403, { error: 'forbidden' });
        return;
      }
      let bytes = 0;
      for await (const chunk of request) {
        bytes += chunk.length;
        if (bytes > 8192) {
          json(response, 413, { error: 'too_large' });
          return;
        }
      }
    }
    try {
      if (subpath === 'api/state' && request.method === 'GET') {
        json(response, 200, this.state());
        return;
      }
      if (subpath === 'api/pairing/new' && request.method === 'POST') {
        if (this.bridge.pairing.device) {
          json(response, 409, { error: 'already_paired' });
          return;
        }
        this.bridge.pairing.createPairingCode();
        json(response, 200, this.state());
        return;
      }
      if (subpath === 'api/revoke' && request.method === 'POST') {
        this.bridge.revokeDevice();
        json(response, 200, this.state());
        return;
      }
      json(response, 404, { error: 'not_found' });
    } catch (error) {
      this.log.warn?.(`admin request failed: ${String(error?.message ?? error)}`);
      json(response, 500, { error: 'internal_error', message: 'request failed' });
    }
  }

  state() {
    const state = this.bridge.adminState();
    state.network = {
      port: this.bridge.server?.actualPort ?? null,
      addresses: lanAddresses(),
    };
    state.serverError = this.bridge.serverError
      ? String(this.bridge.serverError.message ?? this.bridge.serverError)
      : null;
    return state;
  }
}

