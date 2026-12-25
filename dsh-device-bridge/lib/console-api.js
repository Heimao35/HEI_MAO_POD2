import { isIPv4 } from 'node:net';

const BODY_LIMIT = 8192;

/** Exact DSH Fetch routes serving the in-DSH device console. */
export const CONSOLE_ROUTES = Object.freeze([
  { action: 'state', path: '/api/dsh-device-bridge/console/state', methods: ['GET'] },
  { action: 'discover', path: '/api/dsh-device-bridge/console/discover', methods: ['POST'] },
  { action: 'pair', path: '/api/dsh-device-bridge/console/pair', methods: ['POST'] },
  { action: 'unpair', path: '/api/dsh-device-bridge/console/unpair', methods: ['POST'] },
  { action: 'revoke', path: '/api/dsh-device-bridge/console/revoke', methods: ['POST'] },
  { action: 'test', path: '/api/dsh-device-bridge/console/test', methods: ['POST'] },
  { action: 'testStop', path: '/api/dsh-device-bridge/console/testStop', methods: ['POST'] },
]);

function jsonResponse(value, status = 200) {
  return new Response(JSON.stringify(value), {
    status,
    headers: {
      'content-type': 'application/json; charset=utf-8',
      'cache-control': 'no-store',
      'x-content-type-options': 'nosniff',
    },
  });
}

function errorStatus(code) {
  return {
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
  }[code] ?? 409;
}

function bridgeErrorResponse(error) {
  const code = typeof error?.code === 'string' && error.code ? error.code : 'request_failed';
  return jsonResponse({ error: code, message: String(error?.message ?? error) }, errorStatus(code));
}

async function readJson(request, { allowEmpty = false } = {}) {
  let bytes;
  try {
    bytes = Buffer.from(await request.arrayBuffer());
  } catch {
    return { ok: false, response: jsonResponse({ error: 'bad_request' }, 400) };
  }
  if (bytes.length > BODY_LIMIT) {
    return { ok: false, response: jsonResponse({ error: 'too_large' }, 413) };
  }
  const text = bytes.toString('utf8');
  if (text === '') {
    return allowEmpty
      ? { ok: true, value: {} }
      : { ok: false, response: jsonResponse({ error: 'invalid_json' }, 400) };
  }
  try {
    const value = JSON.parse(text);
    if (!value || typeof value !== 'object' || Array.isArray(value)) {
      return { ok: false, response: jsonResponse({ error: 'invalid_body' }, 400) };
    }
    return { ok: true, value };
  } catch {
    return { ok: false, response: jsonResponse({ error: 'invalid_json' }, 400) };
  }
}

/**
 * Handle one authenticated console route. The DSH connection service has
 * already enforced owner-only authentication and the Host/Origin fence; these
 * handlers mirror the local admin API's validation and bridge calls.
 */
export async function handleConsoleRequest(bridge, action, request) {
  if (!bridge || bridge.closed) {
    return jsonResponse({ error: 'closed', message: 'bridge is closed' }, 503);
  }
  if (!request) return jsonResponse({ error: 'bad_request' }, 400);
  const method = request.method;
  if (action === 'state') {
    if (method !== 'GET') {
      return new Response('method not allowed', { status: 405, headers: { allow: 'GET' } });
    }
    return jsonResponse(bridge.admin.state());
  }
  if (method !== 'POST') {
    return new Response('method not allowed', { status: 405, headers: { allow: 'POST' } });
  }

  if (action === 'discover') {
    const body = await readJson(request, { allowEmpty: true });
    if (!body.ok) return body.response;
    if (body.value.host !== undefined
      && (typeof body.value.host !== 'string' || !isIPv4(body.value.host))) {
      return jsonResponse({ error: 'invalid_host', message: '设备 IP 必须是 IPv4 地址' }, 400);
    }
    await bridge.searchDevices(body.value.host ? { host: body.value.host } : {});
    return jsonResponse(bridge.admin.state());
  }

  if (action === 'pair') {
    const body = await readJson(request);
    if (!body.ok) return body.response;
    if (typeof body.value.deviceId !== 'string') {
      return jsonResponse({ error: 'invalid_device_id' }, 400);
    }
    try {
      const job = bridge.startPairing(body.value.deviceId);
      return jsonResponse({ ...bridge.admin.state(), pairingInProgress: job }, 202);
    } catch (error) {
      return bridgeErrorResponse(error);
    }
  }

  if (action === 'unpair') {
    const body = await readJson(request, { allowEmpty: true });
    if (!body.ok) return body.response;
    try {
      await bridge.unpairDevice();
      return jsonResponse(bridge.admin.state());
    } catch (error) {
      return bridgeErrorResponse(error);
    }
  }

  if (action === 'revoke') {
    const body = await readJson(request, { allowEmpty: true });
    if (!body.ok) return body.response;
    try {
      bridge.revokeDevice();
      return jsonResponse(bridge.admin.state());
    } catch (error) {
      return bridgeErrorResponse(error);
    }
  }

  if (action === 'test') {
    const body = await readJson(request, { allowEmpty: true });
    if (!body.ok) return body.response;
    try {
      return jsonResponse(bridge.startDeviceTest(), 202);
    } catch (error) {
      return bridgeErrorResponse(error);
    }
  }

  if (action === 'testStop') {
    const body = await readJson(request, { allowEmpty: true });
    if (!body.ok) return body.response;
    try {
      return jsonResponse(bridge.stopDeviceTest());
    } catch (error) {
      return bridgeErrorResponse(error);
    }
  }

  return jsonResponse({ error: 'not_found' }, 404);
}
