# DSH Device Bridge

这是一个 DeepSeek Harness（DSH）Host + Client 组合插件：把电脑上**DSH 主视图当前聚焦的根会话**整理成一条适合小屏幕显示的简化时间线，交给一个已配对的局域网设备；设备可以显示步骤、当前命令，可以对一个等待中的权限申请做**允许一次/拒绝**，也可以发送“停止本轮”。

本插件只负责电脑侧。设备侧的显示、配网和网络客户端由另一个工程实现。插件不修改 DSH 的界面、会话日志格式或现有权限策略。

> **简单模式安全提示：** 当前设备链路是**明文 TCP**，不提供 TLS、证书、加密或完整性校验。一次性配对码和设备 token 只用于简单的连接管理，不能作为安全边界。任何能访问 TCP `47321` 的局域网设备都可以读取任务内容，并可能伪造审批或停止请求。只应在受信任的家庭局域网中使用，不要把该端口暴露到互联网。插件仍保留本机管理页的随机 URL token，防止普通网页直接操作管理页。

> 本版本针对 DSH Desktop `0.2.2-rc.1`（DSH Host API `0.2.x`）编写。插件依赖 DSH 的 Host 事件和审批 waterfall 接口，DSH 升级后需要重新验证；不要把这里的接口当作 DSH 对外承诺的长期稳定 API。

## 1. 功能边界

插件做：

- 通过随包的 DSH Client 插件跟随 DSH 主视图当前聚焦的会话；
- 监听 DSH 根会话（root agent）的运行事件；
- 将用户消息、可见的助手文字、工具调用命令、工具结果状态和错误整理成显示项目；
- 为一个已连接设备提供明文 TCP 端点和一次性配对；
- 当前设备在线时，接管镜像会话的权限申请，让设备可以“允许一次”或“拒绝”；
- 接收设备的“停止本轮”并映射为 DSH 的当前轮次取消；
- 在本机提供配对和连接状态的管理页面。

插件不做：

- 设备端自行切换会话。设备只能显示插件当前镜像的那一个会话；
- 把电脑桌面截图或视频流送到设备；
- 转发隐藏思考内容、逐 token 流、完整终端输出、文件内容/diff 或图片；
- 处理 `ask_user_question` 或计划审批；它们仍然留在桌面端；
- “总是允许”、修改审批策略或修改沙箱权限预设；
- 在设备端编辑 DSH 会话、发送提示词或执行任意 DSH 方法；
- 控制设备熄屏/唤醒、Wi-Fi 开关、蓝牙共存或电源策略；
- 多设备同时控制；当前只允许一个配对设备和一个认证连接。

设备侧最终只需要理解下面第 5 节的少量消息类型，不需要理解 DSH 的会话、工具或 RPC 协议。

## 2. 安装插件

### 2.1 通过 DSH 插件管理器

在当前 DSH Desktop 中：

1. 打开 **插件** 页面；
2. 选择 **添加插件** → **安装第三方插件**；
3. 在本地目录/包名输入框中输入本目录的绝对路径；
4. 按提示安装，若 DSH 提示需要重启，请重启 DSH。

本包同时包含 Host 半侧和 Client 半侧。DSH 会从同一包的 `dsh.client` 声明加载浏览器半侧；安装或替换插件后需要重启 DSH（至少重新加载 Web 界面），才能让“跟随当前聚焦会话”的 Client 半侧生效。

本目录没有 npm 依赖，也不需要构建步骤。不要修改 DSH 安装目录里的 `app.asar`。

参考绝对路径形式：

```text
F:\PROJECT\HEI_MAO_POD_2\CODE\HEI_MAO_POD2\dsh-device-bridge
```

实际路径以本目录为准。

### 2.2 配置

默认值即可工作。需要修改时，在启动 DSH 的环境中设置以下变量：

| 变量 | 默认值 | 说明 |
|---|---|---|
| `DSH_DEVICE_BRIDGE_PORT` | `47321` | 设备明文 TCP 端口 |
| `DSH_DEVICE_BRIDGE_HOST` | `0.0.0.0` | 设备明文 TCP 监听地址；只允许特定网卡时可以改成电脑的局域网地址 |
| `DSH_DEVICE_BRIDGE_ADMIN_PORT` | `47322` | 本机管理页面端口；端口占用时会自动尝试后续端口 |
| `DSH_DEVICE_BRIDGE_DATA_DIR` | `<DSH_HOME>/device-bridge` | 配对记录和管理 URL 的目录 |

`DSH_HOME` 未设置时通常是 `%USERPROFILE%\.dsh`（Windows）或 `~/.dsh`（Linux/macOS）。

插件启动后：

- 管理页 URL 会写入 `<数据目录>/admin-url.txt`；
- DSH 日志里也会出现 `[dsh-device-bridge] local admin page: ...`；
- 不要把这个 URL 或其中的 token 提供给设备；设备不需要访问管理页。

Windows 首次使用时，需要在防火墙中允许 DSH 所在程序通过**专用网络**访问 TCP `47321`（或你设置的端口）。路由器若开启 AP 隔离，同一 Wi-Fi 下的设备可能无法访问电脑，这不是协议问题。

### 2.3 数据文件

`<数据目录>` 中会生成：

- `pairings.json`：配对设备的 ID、名称、配对时间和设备 token 的哈希（不保存明文 token）；
- `admin-url.txt`：本机管理页地址；
- `pairings.json.corrupt-*`：仅在配对文件损坏并需要保留证据时出现。

简单模式不生成证书或私钥文件。插件不把会话内容、命令输出或审批文本写入磁盘。

## 3. 首次运行与配对

1. 启动 DSH 后打开管理页，确认页面显示：
   - “连接地址”中的局域网地址和监听端口；
   - 一次性 **6 位数字配对码**（有效期 15 分钟）；
   - 当前镜像会话。
2. 设备用**普通 TCP** 连接管理页显示的 IP 和端口。没有服务器证书，也不需要 TLS 或 mbedTLS 配置。
3. 设备尚无 token 时，发送一次 `pair` 消息，带上管理页的配对码、稳定的 `deviceId` 和可读的 `deviceName`；
4. 配对成功后，服务器在 `welcome.token` 中下发一个随机设备 token。设备保存到 NVS，以后每次连接用 `auth`；配对码只能成功使用一次。
5. 之后不需要每次输入配对码，除非管理页撤销设备。

配对码只保存在插件内存里，过期或使用一次后失效。配对接口有按来源 IP 的失败次数限制（默认 60 秒内 8 次失败）。配对码不会写日志。

管理页可以执行：

- 生成新的配对码（仅在未配对时）；
- 撤销已配对设备，使旧 token 失效并自动生成新的配对码；
- 查看在线状态、当前镜像会话和连接地址。

管理页顶部会显示未加密提示。管理页本身只监听 `127.0.0.1`，并使用随机 URL token；设备链路则是明文 TCP，安全范围由你使用的局域网决定。

## 4. 跟随 DSH 当前聚焦的会话

- 本包自带一个很小的 DSH Client 插件（`lib/client.js`）。它读取 DSH 的会话列表 store 和主面板状态 store：
  - 当主面板是会话界面时，取得 `retainedBy.mainView > 0` 的那个会话；
  - 当主面板切到 Plugins/Settings 等全局面板，或者没有会话被选中时，报告“没有聚焦会话”；
  - 会话选择或主面板状态变化时，Client 通过 DSH 已认证的 Host 精确 Fetch 路由 `/api/dsh-device-bridge/focus` 报告；不需要设备参与，也不需要握手或额外密码。
- Host 收到聚焦报告后，以它为准选择当前根会话：
  - 聚焦会话是当前存活的 root agent 时，立即切换镜像并发送 `reset`；
  - 聚焦会话是冷会话、尚未激活、或 subagent 视图时，设备暂时显示“没有活动会话”；当该 ID 对应的 root agent 出现时再自动切换；
  - 聚焦会话是空闲根会话时仍镜像它，设备显示标题和 `idle`；
  - 直接提示词、后台调度、Goal 注入、工具事件和其他会话的运行状态都不会把视图从聚焦会话移开。
- 设备不能切换会话，也不会收到会话列表。会话切换只由电脑端 DSH 界面的聚焦状态触发。
- 如果没有收到任何 UI 聚焦报告（例如 headless DSH、没有 Web 界面、Client 半侧未加载或版本不兼容），Host 会退回旧的回退规则：跟随最近一次收到人类文字提示词的根会话；如果还没有提示词，则选择最近活跃的根会话。管理页的“当前镜像会话 → 选择来源”会显示当前是“DSH 界面当前选中的会话”还是“回退选择”。
- 如果同时打开多个 DSH Web 界面或浏览器窗口，它们都会向同一个 Host 报告聚焦状态；当前实现以最后收到的一次报告为准。DSH Desktop 单窗口使用时不存在这个问题。
- 只跟踪 **root agent**，不跟踪 subagent 作为独立会话；subagent 的工作会体现在父会话的工具调用和结果中。聚焦到 subagent 视图时，设备不会把父会话当作替代品显示。
- 当前会话变化、设备重连或插件重载时，电脑会发送 `reset`，设备先清空再重建显示。设备没有持久历史；重连时看到的是电脑当前内存窗口，窗口最多 40 条显示项目。
- 插件只从它开始观察之后的事件构建时间线，不读取/回放过去的完整会话日志作为补历史。

设备上的“停止”映射到 DSH 当前轮次取消，参数与桌面端停止按钮一致：取消当前轮次，但保留待处理 inbox 中的排队消息。它不是进程暂停，也不回滚已经执行的工具操作；如果 DSH 中还有排队工作或目标自动续行，后续状态仍以 DSH 实际事件为准。

## 5. 设备协议

> 0.3.0 把设备链路改为**明文 TCP**，协议版本升为 `2`；0.2.0 的聚焦跟随语义保留，`reset`/`update` 的消息结构基本不变。这里的“版本 2”是设备 JSON 协议版本，不是 DSH 版本。

### 5.1 传输与分帧

- 使用**明文 TCP**，没有 TLS/DTLS、证书或传输加密；设备是 TCP 客户端，电脑插件是服务器；
- 默认端口 `47321`；
- 设备直接连接管理页显示的局域网 IPv4/端口，不需要预置证书或指纹；
- 每个帧由：

```text
4 字节无符号大端长度 N
N 字节 UTF-8 JSON 对象
```

组成。`N` 最大 `8192`。JSON 必须是对象，不能是数组或裸字符串。长度不合法、JSON 非法或消息不是对象时，服务器发送 `error` 并关闭连接。设备同样应限制自己的接收缓冲和发送帧长度。

所有消息都包含：

```json
{ "v": 2, "type": "..." }
```

`v` 当前固定为 `2`。版本不符会收到 `unsupported_protocol` 并关闭连接。

### 5.2 连接流程

```text
设备建立明文 TCP 连接
  ↓
设备发送 pair 或 auth
  ↓
服务器发送 welcome
  ↓
服务器发送 reset（清空设备当前显示）
  ↓
服务器发送 update 操作（当前时间线项目）
  ↓
后续 update/open_approval/ping 等
```

服务器在收到 `pair` 或 `auth` 前，不会发送普通显示数据。连接后 10 秒内没有完成认证，服务器会发送 `auth_timeout` 并关闭。

`welcome`：

```json
{
  "v": 2,
  "type": "welcome",
  "protocol": "dsh-device-bridge/2",
  "deviceId": "dev-01",
  "deviceName": "HEI MAO POD",
  "serverName": "DESKTOP-PC",
  "heartbeatSec": 15,
  "maxFramePayload": 8192,
  "approvalTakeover": true,
  "token": "……"
}
```

- `token` **只在首次配对成功的 `welcome` 中出现**；
- 以后使用 `auth` 重连时 `welcome` 没有 `token`；
- 设备必须把首次配对收到的 token 保存到 NVS；它是设备身份凭据，不能显示在屏幕上；
- `serverName` 仅用于显示。

设备发给服务器的 `pair`：

```json
{
  "v": 2,
  "type": "pair",
  "deviceId": "dev-01",
  "deviceName": "HEI MAO POD",
  "code": "123456"
}
```

- `deviceId`：稳定字符串，匹配 `^[A-Za-z0-9._:-]{1,64}$`；建议使用芯片 MAC 或产品序列号；
- `deviceName`：1–64 个可打印字符，用于管理页显示；
- `code`：管理页显示的 6 位数字配对码；服务端会忽略空格和标点后比较。

设备发给服务器的 `auth`：

```json
{
  "v": 2,
  "type": "auth",
  "deviceId": "dev-01",
  "token": "……"
}
```

认证失败时服务器发送 `error`（例如 `auth_failed`）并关闭。设备应退回“需要重新配对”状态，而不是无限重试配对码。

服务器同一时刻只接受一个已认证设备。一个已经通过认证的同一设备再次连接时，新连接会替换旧连接，旧连接被关闭；新连接仍会收到当前视图和待审批提示。

### 5.3 当前视图：`reset` 与 `update`

#### `reset`

```json
{
  "v": 2,
  "type": "reset",
  "seq": 1,
  "session": { "title": "修复构建脚本" },
  "binding": "32位十六进制字符串",
  "runState": "running",
  "approval": null,
  "serverTime": 1798125964197
}
```

- `reset` 表示：**清空设备上的时间线、当前审批和旧会话状态**，再使用本消息的 `session`/`binding`/`runState`/`approval`；
- `session` 为 `null` 表示电脑端当前没有可镜像会话；
- `binding` 是该会话当前绑定的不透明字符串，可为 `null`。设备在 `stop` 中必须原样回传最近一次 `reset` 的 `binding`；
- `runState` 是 `running` 或 `idle`；
- `approval` 通常是 `null`；如果设备连接被同一设备的新连接替换时正有一个等待中的审批，它会是下面定义的审批对象；
- 设备应把 `reset` 当作完整状态重建，不能保留旧 `items`，即使重连后只看到这一个 `reset`。

#### `update`

```json
{
  "v": 2,
  "type": "update",
  "seq": 2,
  "ops": [
    { "op": "upsert_item", "item": {} }
  ]
}
```

`ops` 按数组顺序应用。支持的 op：

| op | 字段 | 说明 |
|---|---|---|
| `upsert_item` | `item` | 按 `item.id` 更新已有项目或追加到末尾 |
| `remove_item` | `id` | 删除时间线项目 |
| `set_title` | `title` | 更新当前会话标题（`title` 为 1–160 字节的纯文本） |
| `set_run_state` | `state` | `running` 或 `idle` |
| `open_approval` | `approval` | 打开/更新一个审批弹窗；通常同一时刻只有一个 |
| `close_approval` | `id`、`outcome` | 关闭指定审批；`outcome` 为 `allowed`、`denied`、`cancelled` 或 `delegated` |

设备应忽略不认识的 op（同版本内向前兼容），但必须按顺序应用已认识的 op。

`seq` 从每次新认证连接（或同一设备的新连接替换）开始从 1 递增。`ping`、`welcome`、`ack`、`error` 不计入该序号。设备可以用来做调试检查，但 TCP 本身已经保证顺序。

#### 时间线项目 `item`

```json
{
  "id": "tool:call_00_DU60SKWyHxl9eZA1otyJ7721",
  "kind": "command",
  "title": "pwsh",
  "text": "npm test",
  "state": "running",
  "result": "……"
}
```

- `id`：不透明字符串，设备只用于匹配更新/删除；长度不超过 96 字节；
- `kind`：`user`、`assistant`、`command` 或 `notice`；
- `title`：显示用标签，最多 96 字节。例如用户/助手/错误标签或工具名；
- `text`：主体文本，最多 900 字节，已经是纯文本（可能包含 Markdown 符号，但不需要解析 Markdown）；
- `state`：仅 `command` 使用，`running`、`done`、`failed` 或 `cancelled`；
- `result`：仅失败的 `command` 可能带一段简短错误摘要，最多 256 字节。成功命令不带完整输出。

典型项目：

- `user`：用户直接输入的文本（`title` 为“用户”）；
- `assistant`：模型已提交的一步可见文字（`title` 为“DSH”）；**不是逐 token 流**；
- `command`：工具调用，`title` 为工具名，`text` 为命令或参数摘要；`state` 在开始时是 `running`，工具结果提交后变成 `done`/`failed`；
- `notice`：错误或简短状态提示（例如代理运行错误）。

工具调用开始时电脑就把 `command` 项目发给设备，因此设备可以在命令执行期间显示“正在执行”；这一项目同时是后续审批弹窗的上下文。

#### 审批对象

```json
{
  "id": "ap_……",
  "title": "允许本次操作？",
  "tool": "pwsh",
  "text": "npm test",
  "scope": "once",
  "reason": "需要在工作区外运行测试",
  "cwd": "C:\\work\\project"
}
```

- `id`：本次审批的一次性标识；设备提交决定时必须原样回传；
- `title`：固定为允许类提示，设备只需要按自己的风格显示；
- `tool`：工具名；
- `text`：命令或参数摘要；它来自触发审批的工具调用，**不是**让设备自行查询 DSH；
- `scope`：固定为 `once`；设备 UI 应明确表示“允许本次”；
- `reason`、`cwd`：如果 DSH 提供且长度允许，则出现；设备可显示在次要区域或滚动区域。

只有当前被镜像根会话的审批才可能出现在设备上，而且必须能关联到一条可完整显示的当前工具调用。命令/参数太长、工具调用不在插件观察范围内、或审批没有携带可关联信息时，插件会让它留在桌面端处理，避免设备在信息不完整时批准。

### 5.4 设备发给服务器的按键消息

审批决定：

```json
{
  "v": 2,
  "type": "approval",
  "id": "ap_……",
  "decision": "allow"
}
```

`decision` 为 `allow` 或 `deny`。它只对应当前等待中的那个审批 ID，并且只生效一次。服务器接受后会发送一条 `close_approval`（`outcome` 为 `allowed`/`denied`）；如果 ID 已过期、已被其他路径处理或不存在，服务器发送 `error`（常见为 `stale_approval`）。

设备应在点击后立即禁用两个按钮，等待 `close_approval` 或 `error`；不要在断线重连后自动重放审批决定。

停止本轮：

```json
{
  "v": 2,
  "type": "stop",
  "binding": "最近一次 reset 中的 binding",
  "requestId": "stop-001"
}
```

`requestId` 是设备生成的请求标识（最多 96 字节），服务器在 `ack` 中回显。服务器发送：

```json
{
  "v": 2,
  "type": "ack",
  "for": "stop",
  "requestId": "stop-001",
  "ok": true
}
```

`ok=false` 时可能带 `code`：

- `bad_request`：字段缺失或格式不合法；
- `stale_binding`：会话已经切换或 `binding` 已失效；
- `not_running`：当前会话没有正在运行的轮次；
- `cancel_failed`：调用 DSH 取消失败。

`ok=true` 只表示取消请求已被接受，不表示已经停稳。设备应以之后收到的 `set_run_state`/`reset` 和工具结果项目为准。停止当前轮次与桌面端停止按钮一致：排队输入会保留；如果 DSH 继续处理排队内容，设备会继续收到事件。

设备也可以发送：

```json
{ "v": 2, "type": "pong", "t": 1798125964197 }
```

`t` 可选，服务器会忽略它。任何合法设备消息都会刷新连接活跃时间。

### 5.5 心跳

服务器每 15 秒发送：

```json
{ "v": 2, "type": "ping", "t": 1798125964197 }
```

设备必须回复 `pong`（或发送其他合法消息）。连续约 45 秒没有任何设备数据，服务器会主动断开连接；当 TCP 连接已被明确关闭时，服务器会更快发现。心跳超时后，服务器会把当前设备相关的待审批退回桌面端。

### 5.6 错误

服务器发送：

```json
{ "v": 2, "type": "error", "code": "auth_failed", "message": "device authentication failed" }
```

设备应识别的主要 `code`：

- `auth_required`：认证前尝试发送显示/审批/停止消息；
- `auth_failed`：设备 ID 或 token 不正确；
- `invalid_device_id`、`invalid_device_name`；
- `already_paired`：已经存在配对设备；
- `pairing_unavailable`、`pairing_expired`、`pairing_invalid`；
- `rate_limited`：来源 IP 配对/认证失败过多；
- `auth_timeout`：连接后 10 秒内未开始认证；
- `unsupported_protocol`、`unsupported_type`；
- `invalid_frame_length`、`invalid_json`、`invalid_message`、`protocol_error`；
- `internal`；
- `invalid_approval`、`invalid_decision`、`stale_approval`。

针对认证、配对或协议错误的错误消息后，服务器通常会关闭连接。`stale_approval`/`invalid_decision` 针对的是仍保持认证的连接；设备应关闭对应审批弹窗并且不重试。

### 5.7 重连与状态一致性

- 每次新的认证连接都从 `welcome` → `reset` 开始；设备必须用 `reset` 替换整个本地视图。
- 设备断线后，之前显示的项目和审批都可能过期；不要把它们当作实时状态继续显示。
- 插件或 DSH 重启后，设备使用 `auth`（不是配对码）重连。
- 服务器替换同一设备的旧连接时，新连接会收到当前 `reset`；如果当时有等待中的审批，`reset.approval` 会带上它。
- 设备不需要、也不应该缓存完整会话历史到 Flash。

## 6. 权限接管的准确语义

- 设备通过 TCP 连接和设备 token 认证，并且当前镜像会话有审批请求时，插件在 DSH 的 `approval/request` waterfall 中**先于桌面 Web 转发器**处理该请求。插件不调用 `next()`，因此桌面端不会收到这个审批事件，也就**不会弹出桌面审批弹窗**。这不是“先显示桌面弹窗再关闭”，而是设备在线时直接由设备接管，避免两个入口同时可点击。
- 设备离线、没有当前会话、审批不属于镜像会话、审批上下文不完整，或插件把请求退回桌面时，插件调用 `next()`，桌面端恢复原来的行为。
- 设备断线或切换当前会话时，插件会把设备持有的等待中/排队中的审批交给正常 DSH 应答链（`next()`），不会自动允许或自动拒绝。
- 成功停止当前轮次时，待审批随轮次取消以 `cancelled` 结束，不转到桌面端。
- 插件被卸载/重载时，设备持有的待审批以 `cancelled` 结束，不调用桌面应答链；这样卸载流程不会被一个刚弹出的桌面审批无限阻塞。此时同样不会自动允许。
- 设备一次只显示一个审批；如果多个审批同时到来，后续审批在插件内部排队，当前审批结束后再发送给设备。
- 如果设备的决定到达时该审批已经过期或已经被其他路径处理，服务器返回 `stale_approval`。
- 只有 `allowed-once` 会被提交给 DSH；不会发送“总是允许”。`deny` 映射为 `rejected`。
- 如果某个插件也以更高优先级拦截 `approval/request`，它可能先于本插件处理请求；当前默认 DSH 配置不包含这样的插件。升级 DSH 或添加审批类插件后需要重新验证。
- 这条路径依赖 DSH 的 `approval/request`、`session/event` 和 `agent.cancel()` 行为。插件声明兼容 DSH `0.2.x`，不保证未来 DSH 版本继续兼容。

## 7. 给设备端 agent 的实现清单

1. **普通 TCP 客户端**
   - 使用明文 TCP 连接管理页显示的 IPv4/端口；不需要 TLS、证书、mbedTLS 或服务器证书校验；
   - 连接管理页显示的 IPv4/端口。不要监听设备端口；设备作为客户端主动连电脑；
   - 本链路没有加密；只在受信任的局域网中开启，不要接受来自互联网的连接。

2. **帧解析**
   - 4 字节大端长度 + JSON，最大 8192 字节；
   - 使用固定上限的接收缓冲；长度非法立即断开；校验未来 `v` 不是 2 时断开或提示升级；
   - 不要把 JSON 直接拼到 LVGL 对象上，先复制字段到有界缓冲区。

3. **配网/配对界面**
   - 保存 `deviceId`、`deviceName`、服务器地址和端口；
   - 有 token 时用 `auth`；无 token 时让用户输入配对码并用 `pair`；
   - 配对成功后保存 `welcome.token` 到 NVS，并清除配对码输入；
   - 如果收到 `auth_failed`，不要无限自动重试；提示用户重新配对；
   - 管理页生成的配对码有效期 15 分钟，失效后请用户在电脑管理页重新生成。

4. **显示状态机**
   - 推荐本地状态：`connected`、`title`、`runState`、`items[]`、`approval`、`binding`；
   - 收到 `reset`：清空 `items[]` 和旧审批，设置 `title/session`、`binding`、`runState`、`approval`；
   - 收到 `update`：按顺序应用 op；
   - `upsert_item`：同 ID 原地更新，否则追加；`remove_item`：删除；
   - 用户时间线可以自动滚到最新，但用户手动上滚时不要强制跳回；
   - 客户端只对当前 `approval.id` 响应；`close_approval` 的 ID 不匹配时忽略；
   - 收到 `error.stale_approval` 时关闭当前审批，不自动重发；
   - 断线时显示离线，不要继续把旧 `runState` 当作实时状态。

5. **按键**
   - 审批弹窗：只用“允许本次”和“拒绝”；点击后禁用按钮，等待 `close_approval` 或错误；
   - 停止按钮：只在 `runState == "running"` 且有 `binding` 时可用；发送 `stop` 后显示“正在停止”，等待 `ack` 和后续状态；
   - 不提供会话列表、会话切换或发送任意命令/提示词的入口；
   - 应用层不应重放已经提交的审批决定或停止请求。

6. **屏幕与设备资源**
   - 设备侧收到审批时是否点亮屏幕，由设备电源策略决定；本插件不控制背光、休眠或屏幕唤醒，也不会改变现有锁屏/触摸行为；
   - 设备需要保持 Wi-Fi 数据链路；这会涉及 U4 上电、Wi-Fi 与蓝牙互斥以及功耗。插件不包含这部分固件工作；
   - 不要在 Flash 中保存时间线、命令文本或审批文本，只保存配对凭据和连接配置。

7. **建议的验收场景**
   - 首次配对、保存 token、重连 `auth`、管理页撤销后旧 token 被拒；
   - 电脑重启/DSH 重启后设备能自动重连并收到 `reset`；
   - 用户在电脑上点击另一个会话（即使不发送提示词），设备切换会话；发送提示词或后台任务不会改变当前聚焦会话；打开 Plugins/Settings 等全局面板时设备显示没有聚焦会话；
   - 关闭 DSH 界面后设备保持最后一次视图，重新打开并选择会话后继续跟随；如果 Client 半侧没有加载，管理页显示“回退选择”并使用最近提示词规则；
   - 设备在线时批准和拒绝各一次，桌面端不出现重复审批入口；
   - 设备断线后，桌面端收到待审批请求；
   - 审批进行中按“停止本轮”，设备审批弹窗关闭，并看到最终 idle；
   - 设备长时间运行、心跳丢失、重连后不显示过期审批；
   - 协议版本不是 2 时设备提示升级；
   - 大命令/大工具参数触发“留在桌面端”的回退，而不是在设备上显示截断的允许按钮。

## 8. 开发与验证状态

- 插件 Host 半侧完全使用 Node.js 内置模块（`net`、`http`、`crypto`、`fs` 等），Client 半侧是手写的 `window.__ModuleLoader__` bundle，没有运行时依赖，没有构建步骤。
- 目录 `test/` 包含帧、配对、明文 TCP 设备端点、会话投影、审批协调、内嵌桥接、管理页、Host 入口注册，以及 Client 焦点上报和 Host 焦点路由的 Node 测试。
- 当前环境使用 Node 24 逐文件执行测试，25 个测试全部通过；测试覆盖本地明文 TCP 连接、配对/重连、视图分发、审批接管和断线回退，以及用一个模拟的 DSH `sessions`/`layout` store 验证 Client 半侧如何报告选中会话、全局面板焦点和 `null`。`node:test` 的标准子进程运行方式在某些受限环境中被禁止，所以本机验证采用逐文件运行。
- **尚未把该插件加载到正在运行的 DSH Desktop 实例中做端到端验证。** 在真实 DSH 中需要重点确认：Client bundle 能由当前 DSH 0.2.2-rc.1 的 `dsh.client` 加载链正确加载并收到 `sessions`/`layout` 服务；`retainedBy.mainView` 与当前主面板状态的读取符合真实界面；审批请求确实在桌面 Web 转发器之前被本插件接收、桌面端不会出现重复弹窗、`agent.cancel({kind:"user"}, {keepInbox:true})` 的实际行为、以及 DSH 重载/升级后的 Host 事件兼容性。设备端代码也尚未实现。
