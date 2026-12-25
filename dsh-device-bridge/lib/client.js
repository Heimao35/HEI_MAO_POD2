/**
 * Browser half of dsh-device-bridge.
 *
 * This file is a hand-written DSH client bundle in the same
 * window.__ModuleLoader__ format emitted by the official client packages. It
 * watches which Session DSH currently shows in its main conversation view and
 * reports that selection to the Host half through the authenticated
 * /api/dsh-device-bridge/focus route.
 *
 * It also registers a native "device console" entry in DSH's global sidebar.
 * The page is plain React inside the current Web UI, not an iframe or a second
 * browser page. While that panel is open, focus reporting deliberately keeps
 * the last mirrored session instead of reporting "no session", so opening the
 * device console does not blank the physical display.
 */
window.__ModuleLoader__.load({
  id: "dsh-device-bridge",
  factory: (require) => {
    var module = { exports: {} };
    var exports = module.exports;
    Object.defineProperty(exports, Symbol.toStringTag, { value: "Module" });

    const inject = ["sessions", "layout", "slots", "locale"];
    const PANEL_ID = "dsh-device-bridge-console";
    const NS = "dshDeviceBridge";
    const React = require("react");
    const h = React.createElement;
    const { useState, useEffect, useRef } = React;

    const ZH = {
      "panel.label": "设备控制台",
      "page.title": "设备控制台",
      "page.subtitle": "搜索、配对并管理 DSH 监控设备",
      "page.refresh": "刷新",
      "page.warning": "未加密连接：本插件不开 TLS，也不安装证书。设备在 DSH 监控模式下监听 UDP 47320（发现）和 TCP 47321（连接）；所有会话内容和审批决定都明文传输。配对弹窗由设备屏幕上的用户确认，不能作为安全边界。仅用于受信任的家庭局域网，不要把设备的 47321 端口转发到互联网。",
      "page.loading": "正在读取设备状态…",
      "page.loadError": "无法读取设备状态：{message}",
      "common.retry": "重试",
      "common.cancel": "取消",
      "session.heading": "当前镜像会话",
      "session.title": "标题",
      "session.runState": "状态",
      "session.running": "运行中",
      "session.idle": "空闲",
      "session.none": "电脑端当前没有活动会话",
      "session.source": "选择来源",
      "session.sourceUi": "DSH 界面当前选中的会话",
      "session.sourceUiNone": "DSH 界面未选中会话",
      "session.sourceFallback": "尚无 DSH 界面报告（回退选择）",
      "session.sourceTest": "设备测试（模拟会话）",
      "device.heading": "已配对设备",
      "device.name": "名称",
      "device.id": "设备 ID",
      "device.address": "地址",
      "device.status": "状态",
      "device.pairedAt": "配对时间",
      "device.repair": "处理",
      "device.repairValue": "请先在设备上解除配对，再重新配对",
      "device.unpairProgress": "解除配对",
      "device.unpairProgressValue": "正在等待设备确认……",
      "device.none": "尚未配对",
      "device.noneHint": "设备进入 DSH 监控模式并保持亮屏后，点击“搜索设备”",
      "device.hint": "提示",
      "device.unpair": "解除配对",
      "device.unpairing": "解除中…",
      "device.revoke": "仅删除本机记录",
      "device.unpairHint": "远程解除配对需要设备已连接 Wi-Fi、处于 DSH 监控模式，并且屏幕点亮、未锁屏。电脑会向设备发送 unpair；只有设备返回成功后才删除本机配对记录。设备离线时解除会失败，本机记录会保留。若使用“仅删除本机记录”，设备仍保留旧 token，之后新配对会被设备以 already_paired 拒绝，需要先在设备上解除配对或清空 NVS。",
      "device.confirmUnpairTitle": "要解除配对吗？",
      "device.confirmUnpairBody": "电脑会向设备发送 unpair。需要设备已连接 Wi-Fi、处于 DSH 监控模式、屏幕点亮且未锁屏，且只有设备确认成功后才删除本机记录。",
      "device.confirmUnpair": "确认解除",
      "device.confirmRevokeTitle": "仅删除本机记录？",
      "device.confirmRevokeBody": "不会通知设备。设备仍保留旧 token，之后新配对会被设备以 already_paired 拒绝；需要先在设备上解除配对或清空 NVS。",
      "device.confirmRevoke": "仅删除本机记录",
      "status.connected": "已连接",
      "status.searching": "搜索设备中（自动重连）",
      "status.connecting": "正在连接",
      "status.pairing": "正在配对",
      "status.needs_repair": "需要重新配对",
      "status.unpaired": "未配对",
      "discovery.heading": "搜索设备",
      "discovery.pcName": "本机名称",
      "discovery.port": "发现端口",
      "discovery.lastScan": "上次搜索",
      "discovery.search": "搜索设备",
      "discovery.searching": "搜索中…",
      "discovery.byIp": "按 IP 搜索",
      "discovery.ipPlaceholder": "设备 IP，例如 192.168.1.50",
      "discovery.hint": "如果广播搜索找不到设备，可在设备屏幕上查看 IP 后按 IP 搜索；设备仍需处于 DSH 监控模式并允许被搜索。",
      "discovery.waiting": "等待设备 {device} 屏幕上的配对确认……",
      "discovery.emptyPaired": "未发现已配对设备。请确认设备已连接 Wi-Fi、进入 DSH 监控模式并保持屏幕点亮未锁屏。",
      "discovery.emptyUnpaired": "没有发现设备。请确认设备已连接 Wi-Fi、进入 DSH 监控模式并保持屏幕点亮未锁屏，然后点击“搜索设备”。",
      "discovery.noHost": "请输入设备 IP。",
      "devices.local": "本机已配对",
      "devices.localInvalid": "本机记录已失效",
      "devices.otherPc": "已被其他电脑配对",
      "devices.canPair": "可配对",
      "devices.notOpen": "暂不可配对",
      "devices.notOpenNote": "设备当前未显示可配对确认（可能不在 DSH 监控页面、已经熄屏或锁屏）。",
      "devices.waitingOther": "等待设备确认另一个配对请求。",
      "devices.pair": "配对",
      "computer.heading": "电脑信息",
      "computer.pcName": "本机名称",
      "computer.addresses": "局域网地址",
      "computer.noAddresses": "未发现非回环 IPv4 地址",
      "computer.discoveryPort": "发现端口",
      "computer.connectionMode": "连接方式",
      "computer.connectionModeValue": "电脑主动连接设备；本机不监听设备端口",
      "test.heading": "设备测试",
      "test.status": "状态",
      "test.idle": "未运行",
      "test.starting": "正在启动…",
      "test.running": "正在发送测试步骤",
      "test.approval": "等待设备处理审批",
      "test.question": "等待设备选择选项",
      "test.completed": "测试回合已完成；设备保持测试画面",
      "test.button": "测试按键",
      "test.stop": "停止测试",
      "test.hint": "点击后由插件模拟一轮完整会话，不调用真实模型、不消耗 token。包含用户消息、步骤、行数统计、权限审批、选项问答和最终回答分页；选项问答需要设备声明 user-question-options。",
      "test.runningHint": "测试会话正在设备上运行。请在设备上完成审批和选项问答；需要退出时点击“停止测试”。",
      "test.completedHint": "测试回合已完成，设备保持测试内容。检查完毕后点击“停止测试”返回当前会话。",
      "test.pendingPrompt": "当前有等待中的审批或选项问答，暂时不能开始测试。",
      "test.noDevice": "设备未连接，连接后才能开始测试。",
      "test.questionUnsupported": "当前设备未声明 user-question-options，本次不会出现选项问答弹窗。",
      "notes.deviceError": "设备连接：{message}",
      "notes.testError": "上次设备测试失败：{message}",
      "notes.needsRepair": "本机配对已失效：请先在设备上解除配对，再重新配对。",
      "notes.lastPairError": "上次配对失败：{message}",
      "notes.lastUnpairError": "上次解除配对失败：{message}",
      "notes.discoveryError": "搜索失败：{message}",
      "notes.pairing": "请在设备屏幕上点击“同意”完成配对。",
      "notes.unpairing": "正在向设备确认解除配对……",
      "notes.searching": "正在搜索局域网设备……",
      "errors.invalidHost": "设备 IP 必须是 IPv4 地址",
      "errors.autoSearch": "自动搜索失败：{message}",
      "errors.pairFailed": "配对失败：{message}",
      "errors.unpairFailed": "解除配对失败：{message}",
      "errors.revokeFailed": "删除本机记录失败：{message}",
      "errors.refreshFailed": "刷新失败：{message}",
      "errors.searchFailed": "搜索失败：{message}",
      "errors.testFailed": "启动测试失败：{message}",
      "errors.testStopFailed": "停止测试失败：{message}",
    };

    const EN = {
      "panel.label": "Device Console",
      "page.title": "Device Console",
      "page.subtitle": "Search, pair and manage DSH monitoring devices",
      "page.refresh": "Refresh",
      "page.warning": "Unencrypted link: this plugin uses no TLS and installs no certificate. In DSH monitoring mode the device listens on UDP 47320 (discovery) and TCP 47321 (connection); all transcript content and approval decisions travel in plaintext. Pairing confirmation on the device is a user confirmation, not a security boundary. Use this only on a trusted home LAN and never forward port 47321 to the Internet.",
      "page.loading": "Reading device state…",
      "page.loadError": "Cannot read device state: {message}",
      "common.retry": "Retry",
      "common.cancel": "Cancel",
      "session.heading": "Current mirrored session",
      "session.title": "Title",
      "session.runState": "State",
      "session.running": "Running",
      "session.idle": "Idle",
      "session.none": "No active session on this PC",
      "session.source": "Selection source",
      "session.sourceUi": "Session selected in the DSH UI",
      "session.sourceUiNone": "No session selected in the DSH UI",
      "session.sourceFallback": "No DSH UI report yet (fallback selection)",
      "session.sourceTest": "Device test (simulated session)",
      "device.heading": "Paired device",
      "device.name": "Name",
      "device.id": "Device ID",
      "device.address": "Address",
      "device.status": "Status",
      "device.pairedAt": "Paired at",
      "device.repair": "Action",
      "device.repairValue": "Unpair on the device first, then pair again",
      "device.unpairProgress": "Unpair",
      "device.unpairProgressValue": "Waiting for device confirmation…",
      "device.none": "Not paired",
      "device.noneHint": "Put the device in DSH monitoring mode with the screen on, then click Search devices",
      "device.hint": "Hint",
      "device.unpair": "Unpair",
      "device.unpairing": "Unpairing…",
      "device.revoke": "Delete local record only",
      "device.unpairHint": "Remote unpair requires the device to be connected to Wi-Fi, in DSH monitoring mode, with the screen on and unlocked. The PC sends unpair; the local record is removed only after the device confirms. If the device is offline, unpair fails and the local record stays. Delete local record only does not notify the device: the device keeps the old token, so the next pairing is rejected as already_paired until the device is unpaired or its NVS is cleared.",
      "device.confirmUnpairTitle": "Unpair this device?",
      "device.confirmUnpairBody": "The PC sends unpair to the device. The device must be on Wi-Fi, in DSH monitoring mode, and awake and unlocked; the local record is removed only after the device confirms.",
      "device.confirmUnpair": "Unpair",
      "device.confirmRevokeTitle": "Delete local record only?",
      "device.confirmRevokeBody": "The device is not notified. It keeps the old token, so the next pairing is rejected as already_paired until the device is unpaired or its NVS is cleared.",
      "device.confirmRevoke": "Delete local record",
      "status.connected": "Connected",
      "status.searching": "Searching (auto-reconnect)",
      "status.connecting": "Connecting",
      "status.pairing": "Pairing",
      "status.needs_repair": "Needs pairing again",
      "status.unpaired": "Not paired",
      "discovery.heading": "Search devices",
      "discovery.pcName": "PC name",
      "discovery.port": "Discovery port",
      "discovery.lastScan": "Last search",
      "discovery.search": "Search devices",
      "discovery.searching": "Searching…",
      "discovery.byIp": "Search by IP",
      "discovery.ipPlaceholder": "Device IP, for example 192.168.1.50",
      "discovery.hint": "If broadcast search cannot find the device, read its IP on the device screen and search by IP. The device must still be in DSH monitoring mode and open to discovery.",
      "discovery.waiting": "Waiting for pairing confirmation on {device}…",
      "discovery.emptyPaired": "No paired device found. Confirm the device is on Wi-Fi, in DSH monitoring mode, with the screen on and unlocked.",
      "discovery.emptyUnpaired": "No devices found. Confirm the device is on Wi-Fi, in DSH monitoring mode, with the screen on and unlocked, then click Search devices.",
      "discovery.noHost": "Enter the device IP.",
      "devices.local": "Paired to this PC",
      "devices.localInvalid": "Local record is stale",
      "devices.otherPc": "Paired to another PC",
      "devices.canPair": "Can pair",
      "devices.notOpen": "Pairing unavailable",
      "devices.notOpenNote": "The device is not showing pairing confirmation (it may not be on the DSH monitoring page, or the screen is off or locked).",
      "devices.waitingOther": "Waiting for the device to confirm another pairing request.",
      "devices.pair": "Pair",
      "computer.heading": "PC information",
      "computer.pcName": "PC name",
      "computer.addresses": "LAN addresses",
      "computer.noAddresses": "No non-loopback IPv4 address found",
      "computer.discoveryPort": "Discovery port",
      "computer.connectionMode": "Connection mode",
      "computer.connectionModeValue": "The PC connects to the device; this PC listens on no device port",
      "test.heading": "Device test",
      "test.status": "Status",
      "test.idle": "Not running",
      "test.starting": "Starting…",
      "test.running": "Sending test steps",
      "test.approval": "Waiting for device approval",
      "test.question": "Waiting for option selection",
      "test.completed": "Test turn completed; the test view stays on the device",
      "test.button": "Test button",
      "test.stop": "Stop test",
      "test.hint": "Click to simulate one complete turn without a real model or token usage. It includes user prompts, steps, line counts, permission approval, option questions and final-answer paging; option questions require the device to declare user-question-options.",
      "test.runningHint": "The test session is running on the device. Complete the approval and option prompts there, then click Stop test to exit.",
      "test.completedHint": "The test turn is complete and the test content stays on the device. Click Stop test to return to the current session when finished.",
      "test.pendingPrompt": "An approval or option prompt is pending; the test cannot start yet.",
      "test.noDevice": "No device is connected. Connect a device before starting the test.",
      "test.questionUnsupported": "The device has not declared user-question-options, so this test will not show an option prompt.",
      "notes.testError": "Last device test failed: {message}",
      "notes.deviceError": "Device connection: {message}",
      "notes.needsRepair": "The local pairing is invalid: unpair on the device, then pair again.",
      "notes.lastPairError": "Last pairing failed: {message}",
      "notes.lastUnpairError": "Last unpair failed: {message}",
      "notes.discoveryError": "Search failed: {message}",
      "notes.pairing": "Click Allow on the device screen to finish pairing.",
      "notes.unpairing": "Waiting for the device to confirm unpair…",
      "notes.searching": "Searching the LAN for devices…",
      "errors.invalidHost": "Device IP must be an IPv4 address",
      "errors.autoSearch": "Automatic search failed: {message}",
      "errors.pairFailed": "Pairing failed: {message}",
      "errors.unpairFailed": "Unpairing failed: {message}",
      "errors.revokeFailed": "Deleting the local record failed: {message}",
      "errors.refreshFailed": "Refresh failed: {message}",
      "errors.searchFailed": "Search failed: {message}",
      "errors.testFailed": "Starting the test failed: {message}",
      "errors.testStopFailed": "Stopping the test failed: {message}",
    };

    const CSS = `
.dbx-page{width:100%;height:100%;min-width:0;min-height:0;color:var(--dsw-alias-label-primary);background:var(--dsw-alias-bg-base);font-size:14px;line-height:1.6;display:flex;overflow:hidden}
.dbx-page *{box-sizing:border-box}
.dbx-scroll{flex:1;min-width:0;min-height:0;overflow:auto;scrollbar-gutter:stable}
.dbx-content{max-width:960px;margin:0 auto;padding:0 clamp(24px,4vw,48px) 48px}
.dbx-heading{display:flex;flex-wrap:wrap;align-items:center;justify-content:space-between;gap:16px;padding-top:28px;margin-bottom:20px}
[data-platform="darwin"] .dbx-heading{padding-top:calc(28px + var(--dsh-frame-top-clearance,0px))}
.dbx-heading h1{margin:0;font-size:20px;font-weight:500;line-height:28px}
.dbx-sub{margin:4px 0 0;color:var(--dsw-alias-label-secondary);font-size:13px;line-height:20px}
.dbx-btn{height:32px;padding:0 13px;border-radius:16px;border:1px solid var(--dsw-alias-border-l1);background:transparent;color:var(--dsw-alias-label-primary);font:inherit;font-weight:500;line-height:20px;cursor:pointer;white-space:nowrap}
.dbx-btn:hover:not(:disabled){background:var(--dsw-alias-interactive-bg-hover,rgba(127,127,127,.12))}
.dbx-btn:disabled{opacity:.4;cursor:default}
.dbx-btn:focus-visible,.dbx-input:focus-visible{outline:2px solid var(--dsw-alias-button-primary-fill,#3b82f6);outline-offset:2px}
.dbx-primary{color:var(--dsw-alias-label-primary-foreground,#fff);background:var(--dsw-alias-button-primary-fill,#3b82f6);border-color:transparent}
.dbx-primary:hover:not(:disabled){background:var(--dsw-alias-button-primary-fill,#3b82f6);filter:brightness(.96)}
.dbx-danger{color:var(--dsw-alias-state-error-primary,#d14343);border-color:var(--dsw-alias-state-error-primary,#d14343)}
.dbx-danger:hover:not(:disabled){background:color-mix(in srgb,var(--dsw-alias-state-error-primary,#d14343) 12%,transparent)}
.dbx-small{height:28px;padding:0 11px;font-size:12px}
.dbx-warning{border:1px solid var(--dsw-alias-border-l1);border-radius:10px;background:var(--dsw-alias-bg-layer-1,rgba(127,127,127,.08));padding:11px 13px;color:var(--dsw-alias-label-secondary);font-size:12px;line-height:1.55;margin-bottom:16px}
.dbx-alert{border:1px solid var(--dsw-alias-state-error-primary,#d14343);border-radius:10px;color:var(--dsw-alias-state-error-primary,#d14343);background:color-mix(in srgb,var(--dsw-alias-state-error-primary,#d14343) 7%,transparent);padding:10px 12px;margin-bottom:14px;overflow-wrap:anywhere}
.dbx-notes{display:flex;flex-direction:column;gap:6px;margin-bottom:16px;color:var(--dsw-alias-label-secondary);font-size:12px}
.dbx-note{overflow-wrap:anywhere}
.dbx-grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(280px,1fr));gap:16px;align-items:start}
.dbx-card{min-width:0;border:1px solid var(--dsw-alias-border-l1);border-radius:12px;background:var(--dsw-alias-bg-layer-1,rgba(127,127,127,.06));padding:17px}
.dbx-card h2{margin:0 0 10px;font-size:14px;font-weight:600;line-height:22px}
.dbx-row{display:flex;justify-content:space-between;gap:14px;padding:6px 0;border-bottom:1px solid var(--dsw-alias-border-l1)}
.dbx-row:last-child{border-bottom:0}
.dbx-row-label{flex:none;color:var(--dsw-alias-label-secondary)}
.dbx-row-value{min-width:0;text-align:right;overflow-wrap:anywhere;font-variant-numeric:tabular-nums}
.dbx-actions{display:flex;flex-wrap:wrap;gap:8px;margin-top:12px}
.dbx-hint{margin:11px 0 0;color:var(--dsw-alias-label-secondary);font-size:12px;line-height:1.55}
.dbx-confirm{margin-top:14px;padding:12px;border:1px solid var(--dsw-alias-state-error-primary,#d14343);border-radius:10px;background:color-mix(in srgb,var(--dsw-alias-state-error-primary,#d14343) 6%,transparent)}
.dbx-confirm-title{font-weight:600;margin:0 0 4px}
.dbx-confirm-body{margin:0;color:var(--dsw-alias-label-secondary);font-size:12px;line-height:1.55}
.dbx-inline-form{display:flex;flex-wrap:wrap;gap:8px;margin-top:10px}
.dbx-input{flex:1;min-width:190px;height:32px;border-radius:8px;border:1px solid var(--dsw-alias-border-l1);background:var(--dsw-alias-bg-base);color:var(--dsw-alias-label-primary);padding:0 10px;font:inherit}
.dbx-input::placeholder{color:var(--dsw-alias-label-secondary)}
.dbx-device-list{display:flex;flex-direction:column;gap:10px;margin-top:8px}
.dbx-device{border:1px solid var(--dsw-alias-border-l1);border-radius:10px;padding:11px;background:var(--dsw-alias-bg-base)}
.dbx-device-head{display:flex;justify-content:space-between;align-items:flex-start;gap:10px}
.dbx-device-name{font-weight:600;overflow-wrap:anywhere}
.dbx-device-meta{margin-top:4px;color:var(--dsw-alias-label-secondary);font-size:12px;line-height:1.5;overflow-wrap:anywhere}
.dbx-device-note{margin-top:6px;color:var(--dsw-alias-label-secondary);font-size:12px;line-height:1.5}
.dbx-badge{flex:none;white-space:nowrap;font-size:12px;color:var(--dsw-alias-label-secondary)}
.dbx-loading{display:flex;align-items:center;justify-content:center;min-height:180px;color:var(--dsw-alias-label-secondary)}
`;

    const fallbackT = (key, params) => {
      let template = ZH[key] ?? key;
      if (params && typeof params === "object") {
        template = template.replace(/\{(\w+)\}/g, (whole, name) => (
          params[name] === undefined || params[name] === null ? "" : String(params[name])
        ));
      }
      return template;
    };

    function messageOf(error) {
      return error && error.message ? String(error.message) : String(error);
    }

    function consoleEndpoint(action) {
      try {
        return new URL(`api/dsh-device-bridge/console/${action}`, document.baseURI).toString();
      } catch {
        return `/api/dsh-device-bridge/console/${action}`;
      }
    }

    async function consoleApi(action, options = {}) {
      const method = options.method ?? "GET";
      const request = {
        method,
        credentials: "same-origin",
        cache: "no-store",
        headers: { accept: "application/json" },
      };
      if (method !== "GET") {
        request.headers["content-type"] = "application/json";
        request.body = JSON.stringify(options.body ?? {});
      }
      const response = await fetch(consoleEndpoint(action), request);
      const text = await response.text();
      let data = null;
      if (text) {
        try { data = JSON.parse(text); } catch { data = null; }
      }
      if (!response.ok) {
        const error = new Error((data && (data.message || data.error)) || ("HTTP " + String(response.status)));
        error.code = data && data.error ? data.error : undefined;
        error.status = response.status;
        throw error;
      }
      return data;
    }

    function formatTime(value) {
      if (!value) return "—";
      const date = new Date(value);
      return Number.isNaN(date.getTime()) ? "—" : date.toLocaleString();
    }

    function statusLabel(t, status) {
      switch (status) {
        case "connected": return t("status.connected");
        case "searching": return t("status.searching");
        case "connecting": return t("status.connecting");
        case "pairing": return t("status.pairing");
        case "needs_repair": return t("status.needs_repair");
        case "unpaired": return t("status.unpaired");
        default: return status == null || status === "" ? "—" : String(status);
      }
    }

    function testPhaseLabel(t, test) {
      if (!test || !test.active) return t("test.idle");
      switch (test.phase) {
        case "starting": return t("test.starting");
        case "running": return t("test.running");
        case "approval": return t("test.approval");
        case "question": return t("test.question");
        case "completed": return t("test.completed");
        default: return test.phase == null || test.phase === "" ? "—" : String(test.phase);
      }
    }

    function renderRow(label, value) {
      return h("div", { className: "dbx-row", key: String(label) },
        h("span", { className: "dbx-row-label" }, label),
        h("span", { className: "dbx-row-value" }, value == null || value === "" ? "—" : String(value))
      );
    }

    function ConsoleIcon({ size }) {
      const edge = typeof size === "number" && size > 0 ? size : 18;
      return h("svg", {
        width: edge,
        height: edge,
        viewBox: "0 0 24 24",
        fill: "none",
        stroke: "currentColor",
        strokeWidth: 1.7,
        strokeLinecap: "round",
        strokeLinejoin: "round",
        "aria-hidden": "true",
        focusable: "false",
      },
        h("rect", { x: "3", y: "4", width: "18", height: "12", rx: "2" }),
        h("path", { d: "M8 20h8" }),
        h("path", { d: "M12 16v4" })
      );
    }

    function ConsolePage(props) {
      const t = props && typeof props.t === "function" ? props.t : fallbackT;
      const [state, setState] = useState(null);
      const [loading, setLoading] = useState(true);
      const [loadError, setLoadError] = useState("");
      const [error, setError] = useState("");
      const [busy, setBusy] = useState(null);
      const [confirm, setConfirm] = useState(null);
      const [manualHost, setManualHost] = useState("");
      const alive = useRef(true);
      const autoSearched = useRef(false);
      const pollBusy = useRef(false);

      useEffect(() => {
        alive.current = true;
        let mounted = true;
        let haveState = false;

        const boot = async () => {
          try {
            const next = await consoleApi("state");
            if (!mounted) return;
            haveState = true;
            setState(next);
            setLoading(false);
            setLoadError("");
            if (!autoSearched.current
              && !next.device.paired
              && !next.pairingInProgress
              && !next.unpairInProgress) {
              autoSearched.current = true;
              setBusy("discover");
              try {
                const scanned = await consoleApi("discover", { method: "POST", body: {} });
                if (mounted) setState(scanned);
              } catch (searchError) {
                if (mounted) setError(t("errors.autoSearch", { message: messageOf(searchError) }));
              } finally {
                if (mounted) setBusy((current) => (current === "discover" ? null : current));
              }
            }
          } catch (loadFailure) {
            if (!mounted) return;
            setLoading(false);
            setLoadError(messageOf(loadFailure));
          }
        };

        const poll = async () => {
          if (pollBusy.current) return;
          pollBusy.current = true;
          try {
            const next = await consoleApi("state");
            if (!mounted) return;
            haveState = true;
            setState(next);
            setLoading(false);
            setLoadError("");
          } catch (pollFailure) {
            if (mounted && !haveState) {
              setLoading(false);
              setLoadError(messageOf(pollFailure));
            }
          } finally {
            pollBusy.current = false;
          }
        };

        void boot();
        const timer = setInterval(() => { void poll(); }, 2000);
        return () => {
          mounted = false;
          alive.current = false;
          if (timer !== null) clearInterval(timer);
        };
      }, []);

      const refresh = async () => {
        if (busy) return;
        setBusy("refresh");
        setError("");
        try {
          const next = await consoleApi("state");
          if (!alive.current) return;
          setState(next);
          setLoading(false);
          setLoadError("");
        } catch (refreshFailure) {
          if (!alive.current) return;
          const text = t("errors.refreshFailed", { message: messageOf(refreshFailure) });
          if (state) setError(text);
          else setLoadError(messageOf(refreshFailure));
        } finally {
          if (alive.current) setBusy((current) => (current === "refresh" ? null : current));
        }
      };

      const perform = async (busyKey, action, body, errorKey) => {
        if (busy) return;
        setBusy(busyKey);
        setError("");
        try {
          const next = await consoleApi(action, { method: "POST", body });
          if (!alive.current) return;
          setState(next);
          setLoading(false);
          setLoadError("");
        } catch (actionFailure) {
          if (!alive.current) return;
          setError(t(errorKey, { message: messageOf(actionFailure) }));
          try {
            const next = await consoleApi("state");
            if (alive.current) setState(next);
          } catch {
            // Keep the previous state; the next poll will retry.
          }
        } finally {
          if (alive.current) setBusy((current) => (current === busyKey ? null : current));
        }
      };

      const search = () => perform("discover", "discover", {}, "errors.searchFailed");
      const manualSearch = (event) => {
        event.preventDefault();
        const host = manualHost.trim();
        if (!host) {
          setError(t("discovery.noHost"));
          return;
        }
        void perform("discover", "discover", { host }, "errors.searchFailed");
      };

      const header = h("header", { className: "dbx-heading" },
        h("div", null,
          h("h1", null, t("page.title")),
          h("p", { className: "dbx-sub" }, t("page.subtitle"))
        ),
        h("button", {
          type: "button",
          className: "dbx-btn",
          disabled: Boolean(busy),
          onClick: () => { void refresh(); },
        }, t("page.refresh"))
      );

      const warning = h("div", { className: "dbx-warning", role: "note" }, t("page.warning"));
      const actionError = error ? h("div", { className: "dbx-alert", role: "alert" }, error) : null;
      const loadFailure = !state && loadError
        ? h("div", { className: "dbx-alert", role: "alert" },
          h("div", null, t("page.loadError", { message: loadError })),
          h("div", { className: "dbx-actions" },
            h("button", {
              type: "button",
              className: "dbx-btn",
              disabled: Boolean(busy),
              onClick: () => { void refresh(); },
            }, t("common.retry"))
          )
        )
        : null;
      const loadingBlock = loading && !state
        ? h("div", { className: "dbx-loading", role: "status" }, t("page.loading"))
        : null;

      let content = null;
      if (state) {
        const device = state.device;
        const info = device.info;
        const focus = state.focus || {};
        const network = state.network || { addresses: [], discoveryPort: state.discoveryPort };
        const paired = Boolean(device.paired);
        const networkBusy = Boolean(busy) || Boolean(state.pairingInProgress) || Boolean(state.unpairInProgress);
        const discovered = Array.isArray(state.discovered) ? state.discovered : [];
        const unpairing = Boolean(state.unpairInProgress) || busy === "unpair";

        const notes = [];
        if (device.error) notes.push(t("notes.deviceError", { message: device.error }));
        if (state.lastTestError) notes.push(t("notes.testError", { message: state.lastTestError }));
        if (device.needsRepair) notes.push(t("notes.needsRepair"));
        if (state.lastPairError) notes.push(t("notes.lastPairError", { message: state.lastPairError }));
        if (state.lastUnpairError) notes.push(t("notes.lastUnpairError", { message: state.lastUnpairError }));
        if (state.discovery && state.discovery.error) {
          notes.push(t("notes.discoveryError", { message: state.discovery.error }));
        }
        if (state.pairingInProgress) notes.push(t("notes.pairing"));
        if (state.unpairInProgress || busy === "unpair") notes.push(t("notes.unpairing"));
        if (busy === "discover") notes.push(t("notes.searching"));
        const notesBlock = notes.length > 0
          ? h("div", { className: "dbx-notes", role: "status" }, notes.map((note, index) => (
            h("div", { className: "dbx-note", key: String(index) }, note)
          )))
          : null;

        const sessionRows = [];
        if (state.session) {
          sessionRows.push(renderRow(t("session.title"), state.session.title));
          sessionRows.push(renderRow(
            t("session.runState"),
            state.runState === "running" ? t("session.running") : t("session.idle")
          ));
        } else {
          sessionRows.push(renderRow(t("session.title"), t("session.none")));
        }
        const test = state.test || {};
        const testActive = Boolean(test.active);
        const source = testActive
          ? t("session.sourceTest")
          : focus.known
            ? (focus.sessionId ? t("session.sourceUi") : t("session.sourceUiNone"))
            : t("session.sourceFallback");
        sessionRows.push(renderRow(t("session.source"), source));
        const sessionCard = h("section", { className: "dbx-card" },
          h("h2", null, t("session.heading")),
          sessionRows
        );

        const deviceRows = [];
        if (paired) {
          deviceRows.push(renderRow(t("device.name"), info && info.name));
          deviceRows.push(renderRow(t("device.id"), info && info.id));
          deviceRows.push(renderRow(t("device.address"), info ? `${info.host}:${info.port}` : ""));
          deviceRows.push(renderRow(t("device.status"), statusLabel(t, device.status)));
          deviceRows.push(renderRow(t("device.pairedAt"), info ? formatTime(info.pairedAt) : ""));
          if (device.needsRepair) deviceRows.push(renderRow(t("device.repair"), t("device.repairValue")));
          if (state.unpairInProgress) {
            deviceRows.push(renderRow(t("device.unpairProgress"), t("device.unpairProgressValue")));
          }
        } else {
          deviceRows.push(renderRow(t("device.status"), t("device.none")));
          deviceRows.push(renderRow(t("device.hint"), t("device.noneHint")));
        }

        let confirmBlock = null;
        if (confirm === "unpair") {
          confirmBlock = h("div", { className: "dbx-confirm", role: "group" },
            h("p", { className: "dbx-confirm-title" }, t("device.confirmUnpairTitle")),
            h("p", { className: "dbx-confirm-body" }, t("device.confirmUnpairBody")),
            h("div", { className: "dbx-actions" },
              h("button", {
                type: "button",
                className: "dbx-btn dbx-danger",
                disabled: networkBusy,
                onClick: () => { setConfirm(null); void perform("unpair", "unpair", {}, "errors.unpairFailed"); },
              }, t("device.confirmUnpair")),
              h("button", {
                type: "button",
                className: "dbx-btn",
                disabled: Boolean(busy),
                onClick: () => setConfirm(null),
              }, t("common.cancel"))
            )
          );
        } else if (confirm === "revoke") {
          confirmBlock = h("div", { className: "dbx-confirm", role: "group" },
            h("p", { className: "dbx-confirm-title" }, t("device.confirmRevokeTitle")),
            h("p", { className: "dbx-confirm-body" }, t("device.confirmRevokeBody")),
            h("div", { className: "dbx-actions" },
              h("button", {
                type: "button",
                className: "dbx-btn dbx-danger",
                disabled: networkBusy,
                onClick: () => { setConfirm(null); void perform("revoke", "revoke", {}, "errors.revokeFailed"); },
              }, t("device.confirmRevoke")),
              h("button", {
                type: "button",
                className: "dbx-btn",
                disabled: Boolean(busy),
                onClick: () => setConfirm(null),
              }, t("common.cancel"))
            )
          );
        }

        const deviceCard = h("section", { className: "dbx-card" },
          h("h2", null, t("device.heading")),
          deviceRows,
          h("div", { className: "dbx-actions" },
            h("button", {
              type: "button",
              className: "dbx-btn dbx-danger",
              disabled: !paired || networkBusy,
              onClick: () => { setConfirm("unpair"); setError(""); },
            }, unpairing ? t("device.unpairing") : t("device.unpair")),
            h("button", {
              type: "button",
              className: "dbx-btn",
              disabled: !paired || networkBusy,
              onClick: () => { setConfirm("revoke"); setError(""); },
            }, t("device.revoke"))
          ),
          confirmBlock,
          h("p", { className: "dbx-hint" }, t("device.unpairHint"))
        );

        const testCanStart = Boolean(test.canStart);
        const testHint = testActive
          ? (test.completed ? t("test.completedHint") : t("test.runningHint"))
          : (!device.connected
            ? t("test.noDevice")
            : (test.pendingPrompt ? t("test.pendingPrompt") : t("test.hint")));
        const testCard = h("section", { className: "dbx-card" },
          h("h2", null, t("test.heading")),
          renderRow(t("test.status"), testPhaseLabel(t, test)),
          h("div", { className: "dbx-actions" },
            h("button", {
              type: "button",
              className: "dbx-btn dbx-primary",
              disabled: networkBusy || !testCanStart,
              onClick: () => { void perform("test", "test", {}, "errors.testFailed"); },
            }, t("test.button")),
            testActive
              ? h("button", {
                type: "button",
                className: "dbx-btn",
                disabled: Boolean(busy),
                onClick: () => { void perform("testStop", "testStop", {}, "errors.testStopFailed"); },
              }, t("test.stop"))
              : null
          ),
          testActive && test.questionSupported === false
            ? h("p", { className: "dbx-hint" }, t("test.questionUnsupported"))
            : null,
          h("p", { className: "dbx-hint" }, testHint)
        );

        const discoveryRows = [
          renderRow(t("discovery.pcName"), state.pcName),
          renderRow(t("discovery.port"), "UDP " + String(network.discoveryPort)),
          renderRow(t("discovery.lastScan"), formatTime(state.discovery && state.discovery.lastScanAt)),
        ];
        let discoveryBody = null;
        if (state.pairingInProgress) {
          discoveryBody = h("p", { className: "dbx-hint" }, t("discovery.waiting", {
            device: state.pairingInProgress.deviceName || "",
          }));
        } else if (discovered.length === 0) {
          discoveryBody = h("p", { className: "dbx-hint" },
            paired ? t("discovery.emptyPaired") : t("discovery.emptyUnpaired")
          );
        } else {
          discoveryBody = h("div", { className: "dbx-device-list" }, discovered.map((item) => {
            let badge = t("devices.notOpen");
            if (item.isLocalDevice && item.paired) badge = t("devices.local");
            else if (item.isLocalDevice && !item.paired) badge = t("devices.localInvalid");
            else if (item.paired) badge = t("devices.otherPc");
            else if (item.pairingOpen) badge = t("devices.canPair");

            const notesForItem = [];
            if (!item.paired && !item.pairingOpen) {
              notesForItem.push(h("div", { className: "dbx-device-note", key: "not-open" }, t("devices.notOpenNote")));
            } else if (item.pairingOpen && state.pairingInProgress) {
              notesForItem.push(h("div", { className: "dbx-device-note", key: "waiting" }, t("devices.waitingOther")));
            }
            const pairButton = item.canPair
              ? h("button", {
                type: "button",
                className: "dbx-btn dbx-primary dbx-small",
                disabled: networkBusy,
                onClick: () => { void perform("pair", "pair", { deviceId: item.deviceId }, "errors.pairFailed"); },
              }, t("devices.pair"))
              : null;
            return h("div", { className: "dbx-device", key: item.deviceId },
              h("div", { className: "dbx-device-head" },
                h("div", { className: "dbx-device-name" }, item.deviceName),
                h("span", { className: "dbx-badge" }, badge)
              ),
              h("div", { className: "dbx-device-meta" }, `${item.host}:${item.tcpPort} · ${item.deviceId}`),
              ...notesForItem,
              pairButton ? h("div", { className: "dbx-actions" }, pairButton) : null
            );
          }));
        }

        const discoveryCard = h("section", { className: "dbx-card" },
          h("h2", null, t("discovery.heading")),
          discoveryRows,
          h("div", { className: "dbx-actions" },
            h("button", {
              type: "button",
              className: "dbx-btn dbx-primary",
              disabled: networkBusy,
              onClick: () => { void search(); },
            }, busy === "discover" ? t("discovery.searching") : t("discovery.search"))
          ),
          h("form", { className: "dbx-inline-form", onSubmit: manualSearch },
            h("input", {
              className: "dbx-input",
              type: "text",
              inputMode: "decimal",
              autoComplete: "off",
              value: manualHost,
              disabled: networkBusy,
              placeholder: t("discovery.ipPlaceholder"),
              onChange: (event) => setManualHost(event.target.value),
            }),
            h("button", {
              type: "submit",
              className: "dbx-btn",
              disabled: networkBusy,
            }, t("discovery.byIp"))
          ),
          h("p", { className: "dbx-hint" }, t("discovery.hint")),
          discoveryBody
        );

        const computerCard = h("section", { className: "dbx-card" },
          h("h2", null, t("computer.heading")),
          renderRow(t("computer.pcName"), state.pcName),
          renderRow(
            t("computer.addresses"),
            Array.isArray(network.addresses) && network.addresses.length
              ? network.addresses.join(", ")
              : t("computer.noAddresses")
          ),
          renderRow(t("computer.discoveryPort"), "UDP " + String(network.discoveryPort)),
          renderRow(t("computer.connectionMode"), t("computer.connectionModeValue"))
        );

        content = h("div", null,
          notesBlock,
          h("div", { className: "dbx-grid" }, sessionCard, deviceCard, testCard, discoveryCard, computerCard)
        );
      }

      return h("div", { className: "dbx-page" },
        h("style", null, CSS),
        h("div", { className: "dbx-scroll" },
          h("div", { className: "dbx-content" },
            header,
            warning,
            actionError,
            loadFailure,
            loadingBlock,
            content
          )
        )
      );
    }

    function apply(ctx) {
      const hasLocale = Boolean(ctx.locale
        && typeof ctx.locale.register === "function"
        && typeof ctx.locale.bind === "function");
      if (hasLocale) {
        ctx.effect(() => ctx.locale.register(NS, { zh: ZH, en: EN }), "dsh-device-bridge: console locale");
      }
      const labelT = hasLocale ? ctx.locale.bind(NS) : fallbackT;

      if (ctx.slots
        && typeof ctx.slots.inject === "function"
        && typeof ctx.slots.register === "function") {
        ctx.slots.inject("main", () => ctx.slots.register({
          name: "main",
          key: PANEL_ID,
          locale: hasLocale ? NS : undefined,
        }, ConsolePage));
        ctx.slots.inject("sidebar.panellist", () => ctx.slots.register({
          name: "sidebar.panellist",
          id: PANEL_ID,
          order: 30,
          locale: hasLocale ? NS : undefined,
          label: () => labelT("panel.label"),
        }, ConsoleIcon));
      }

      const list = ctx.sessions?.list;
      const panelInfo = ctx.layout?.panelInfo;
      if (!list || typeof list.getSnapshot !== "function" || typeof list.subscribe !== "function") return;

      const endpoint = (() => {
        try {
          return new URL("api/dsh-device-bridge/focus", document.baseURI).toString();
        } catch {
          return "/api/dsh-device-bridge/focus";
        }
      })();

      let disposed = false;
      let inFlight = false;
      let dirty = false;
      let timer = null;
      let acknowledged = undefined;
      let retryDelay = 1000;

      const consoleActive = () => {
        if (!panelInfo || typeof panelInfo.getSnapshot !== "function") return false;
        const info = panelInfo.getSnapshot();
        return Boolean(info && info.activePanelId === PANEL_ID);
      };

      const currentFocus = () => {
        if (panelInfo && typeof panelInfo.getSnapshot === "function") {
          const info = panelInfo.getSnapshot();
          if (info && info.activePanelId !== null && info.activePanelId !== undefined) return null;
        }
        const snapshot = list.getSnapshot();
        const byId = snapshot && snapshot.byId;
        if (!byId || typeof byId !== "object") return null;
        for (const row of Object.values(byId)) {
          if (row && Number(row.retainedBy?.mainView ?? 0) > 0) {
            return typeof row.id === "string" && row.id.length > 0 ? row.id : null;
          }
        }
        return null;
      };

      const schedule = (delay) => {
        if (disposed) return;
        if (timer !== null) clearTimeout(timer);
        timer = setTimeout(() => {
          timer = null;
          void flush();
        }, delay);
      };

      async function flush() {
        if (disposed || inFlight) return;
        // The device console is a management view, not a Session. Keep the
        // previous focus (and therefore the device transcript) intact while it
        // is open; leaving the console resumes normal focus reporting.
        if (consoleActive()) return;
        const value = currentFocus();
        if (value === acknowledged && !dirty) return;
        inFlight = true;
        dirty = false;
        try {
          const response = await fetch(endpoint, {
            method: "POST",
            credentials: "same-origin",
            headers: { "content-type": "application/json" },
            body: JSON.stringify({ sessionId: value }),
          });
          if (!response.ok) throw new Error("HTTP " + String(response.status));
          acknowledged = value;
          retryDelay = 1000;
          if (!disposed && (dirty || currentFocus() !== value)) schedule(50);
        } catch {
          if (!disposed) {
            schedule(retryDelay);
            retryDelay = Math.min(retryDelay * 2, 5000);
          }
        } finally {
          inFlight = false;
        }
      }

      const requestSync = () => {
        if (disposed || consoleActive()) return;
        if (currentFocus() === acknowledged) return;
        if (inFlight) {
          dirty = true;
          return;
        }
        schedule(50);
      };

      ctx.effect(() => {
        const disposeSessions = list.subscribe(requestSync);
        const disposePanels = panelInfo && typeof panelInfo.subscribe === "function"
          ? panelInfo.subscribe(requestSync)
          : () => {};
        const onOnline = () => requestSync();
        if (typeof window !== "undefined" && typeof window.addEventListener === "function") {
          window.addEventListener("online", onOnline);
        }
        schedule(0);
        return () => {
          disposed = true;
          disposeSessions();
          disposePanels();
          if (timer !== null) {
            clearTimeout(timer);
            timer = null;
          }
          if (typeof window !== "undefined" && typeof window.removeEventListener === "function") {
            window.removeEventListener("online", onOnline);
          }
        };
      }, "dsh-device-bridge: focus tracking");
    }

    exports.inject = inject;
    exports.apply = apply;
    return module.exports;
  },
});
