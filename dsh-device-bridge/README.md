# DSH Device Bridge

这是一个 DeepSeek Harness（DSH）Host + Client 组合插件：把电脑上 **DSH 主视图当前聚焦的根会话**的**最新一轮任务**整理成适合小屏幕滚动查看的中文文本流，交给一个已配对的局域网设备。用户本轮发送的文字会显示在本轮开头；每个模型思考/工具步骤一行（中文步骤名 + 状态 + 耗时），运行命令步骤可以带一行简短的命令描述；这一轮完成后在同一滚动区显示**完整**最终回答。设备可以对等待中的权限申请做“允许一次/拒绝”，也可以发送“停止本轮”。插件 `0.10.0` 还支持显示编辑/写入步骤的增删行数，在设备声明能力时接管普通选项问答，在设备声明 `voice-input` 后接收麦克风 WAV 并交给本机 faster-whisper sidecar 识别、把用户确认后的识别文本作为普通 prompt 提交给当前空闲会话，并在设备控制台提供“测试按键”来生成一轮不消耗 token 的模拟会话。

协议版本仍为 **v5**，插件版本为 `0.10.0`。在 `0.9.3` 的基础上新增语音输入和设备 prompt；此前的 `0.8.0` 功能（`0.9.3` 按真实节奏减少并放慢测试步骤）保持不变：

- **设备只监听**：设备在“DSH 监控模式”、Wi-Fi 已连接、屏幕点亮未锁屏的状态下响应 UDP 发现并监听 TCP；
- **电脑负责发现、配对和重连**：电脑发起 UDP 搜索、打开设备 TCP 端口、带 token 自动重连；
- **设备只在收到配对请求时弹窗确认**：没有配对码输入，没有证书，也没有 TLS；
- **电脑可以远程解除配对**：`unpair` / `unpair_result` 在 v5 中保留；设备在活动认证连接或临时连接上处理，成功后电脑才删除本机配对；
- **当前一轮完整保留**：电脑保存当前轮的完整用户消息、全部步骤和完整最终回答，按固定上限分页；设备最多只保留两页，滚动到边界时向电脑请求相邻页，不再有 256 步/16 KiB 截断；
- **用户消息与命令摘要**：直接用户消息显示在本轮开头；`pwsh` 等“运行命令”步骤的 `description` 作为一行缩进摘要显示，完整命令、参数和工具结果仍不发送；
- **编辑/写入行数**：成功的编辑/写入步骤完成后，设备收到可选的 `diff: { added, removed }`，分别表示新增/删除行数；新建文件也统计新增行数。插件不发送文件内容或 diff 原文；
- **设备选项问答**：设备在握手结果中声明 `features: ["user-question-options"]` 后，插件可以接管普通的、带选项的阻塞式 `ask_user_question`，只在设备上显示问题和选项，不提供自由文本输入。无选项、带 `intent`、定时问答仍留在桌面端；审批和问答共用队列，同一时刻只有一个阻塞提示；
- **设备语音输入**：设备在成功握手结果里声明 `features: ["voice-input"]` 后，可以上传 16 kHz、单声道、8-bit μ-law WAV（`voice_begin` / `voice_chunk` / `voice_end`）；插件校验、拼接后只通过本机回环地址 `127.0.0.1:9000` 调用现有 `F:\PROJECT\HEI_MAO_POD_2\dsh-whisper` faster-whisper sidecar，并以 `voice_result` 返回识别文本。sidecar 在第一次识别时才惰性启动，插件只停止自己启动的实例。设备声明能力后还可以发送用户在设备上确认的普通 `prompt`；插件通过 DSH Host 的 `sessionController.prompt` 提交给当前聚焦、空闲的根会话，并回 `prompt_result`，不等待模型回复，也不切换会话；
- **DSH 内控制台**：DSH 左侧导航新增“设备控制台”原生面板，用于搜索、配对、解除配对和管理设备，不需要另外打开浏览器页面；
- **设备控制台测试按键**：点击“测试按键”后，插件生成一轮完整模拟会话并发送给设备，包含两条用户消息、多个步骤、命令摘要、编辑/写入行数、权限审批、选项问答、步骤列表和最终回答分页；额外步骤约 40 个，每步间隔 500–800ms，不调用真实 DSH 模型、不消耗 token。测试画面会保留到“停止测试”或设备断开；测试运行中，设备端停止按钮也可结束测试；
- 电脑仍然负责生成所有显示数据，设备仍然只负责显示和回传按键。编辑/写入行数、选项问答和语音输入/设备 prompt 是协议 v5 的可选扩展；不声明问答或 `voice-input` 能力的旧 v5 固件仍可连接，问答会留在桌面端，设备忽略不认识的 `diff` 字段即可。`0.10.0` 的语音输入要求设备声明 `voice-input`；没有声明的设备发送的语音消息会被插件忽略。`0.9.0` 引入、`0.9.3` 调整节奏的测试按键只复用现有 v5 消息，不需要设备端改动；测试的额外分页步骤减少为 40 个，每步间隔 500–800ms，通过正常 `update` 逐个发送，不会在短时间内打满设备事件队列；最终回答仍按正常分页流程发送。

设备熄屏、锁屏、退出 DSH 监控模式或 Wi-Fi 断开时，设备按自己的电源策略停止 UDP 应答、关闭 TCP 监听和连接；之后的重新亮屏/联网由电脑后台重新发现并用 token 自动重连。这是正常的离线/重连流程，不是永久错误。

> **简单模式安全提示：** 当前设备链路是**明文 TCP/UDP**，不提供 TLS、证书、加密或完整性校验。所谓配对 token 只用于让电脑不必每次重新确认，不是安全边界。任何能访问设备 UDP `47320` / TCP `47321` 的局域网设备都能尝试连接，任何能嗅探流量的人都能读取会话内容、配对 token，或伪造审批、问答答案、停止请求、语音 WAV、识别文本和 prompt。上传的语音和确认后的 prompt 会进入当前 DSH 会话；不要把敏感语音在不信任的网络上发送。语音只发送到本机回环的 faster-whisper sidecar，prompt 只交给 DSH Host 的当前聚焦会话。配对弹窗只是让设备屏幕前的用户确认，不能证明请求电脑的身份。只应在受信任的家庭局域网中使用，不要把设备的端口转发到互联网。电脑本机管理页仍使用随机 URL token，并且只监听 `127.0.0.1`。

> **设备固件最低版本要求：** 需要实现本文件 **协议 v5** 的设备固件，包括 v5 的 `reset`/`view_meta`、分页 `page_request`/`page_begin`/`page_items`/`page_end`、`update`、用户消息和最终回答页面，以及已有的 `unpair`。v5 与 v4 的分页视图**不兼容**：v4 固件（插件 `0.6.0`）不认识 `v: 5`，也不支持页面抓取。更早的 v3 固件（P4 `1.1.3` + U4 `1.0.5`）同样不能使用。最低 v5 固件的具体版本号以设备侧发布时的 `version.txt` / `u4_a2dp/version.txt` 为准；请不要只升级 P4 或只升级 U4 的一半。设备的监听条件为“DSH 监控模式 + Wi-Fi 已连接 + 屏幕点亮且未锁屏”；任一条不满足时设备可以停止监听并关闭连接，电脑会继续后台搜索并在条件恢复后自动重连。`0.8.0`/`0.9.0`/`0.9.1`/`0.9.2`/`0.9.3`/`0.10.0` **仍是协议 v5**；编辑/写入行数和设备选项问答是可选扩展：设备要接收选项问答，需在成功握手的 `pair_result`/`auth_result` 中通过 `features` 声明 `user-question-options`，未声明时问答留在桌面端；编辑/写入行数的 `diff` 字段会被不认识它的旧设备忽略。`0.10.0` 的语音输入和 prompt 也需要设备在成功握手的 `pair_result`/`auth_result` 中声明 `voice-input`；未声明的旧 v5 设备继续工作，但插件会忽略其语音消息、也不会接受其 prompt。语音需要设备端支持全文传输的 `voice_begin`/`voice_chunk`/`voice_end`，prompt 属于可选扩展，具体接入见 [DEVICE_V5_OPTIONAL_FEATURES.md](./DEVICE_V5_OPTIONAL_FEATURES.md)。`0.9.0` 引入、`0.9.3` 调整节奏的控制台测试按键只使用现有 v5 消息，不需要设备端改动。

> 本版本针对 DSH Desktop `0.2.2-rc.1`（DSH Host API `0.2.x`）编写。插件依赖 DSH 的 Host 事件、审批 waterfall、用户问答 waterfall 和 Host `sessionController.prompt` 接口，DSH 升级后需要重新验证；不要把这里的接口当作 DSH 对外承诺的长期稳定 API。

## 1. 功能边界

插件做：

- 通过随包的 DSH Client 插件跟随 DSH 主视图当前聚焦的会话；
- 监听 DSH 根会话（root agent）的 `turn`、`step`、`tool` 和 `assistant/message` 事件；
- 每个模型生成步骤生成一行“思考”；每个工具调用生成一行中文工具步骤（例如“运行命令”“读取文件”），只发送步骤名、状态和耗时；
- 把用户直接输入的文字（去掉 time-context/system 注入）放在本轮转录开头；多个排队的用户消息按顺序分隔显示；
- 每个模型生成步骤生成一行“思考”，每个工具调用生成一行中文工具步骤；运行命令步骤额外携带参数 `description` 作为一行缩进摘要；
- 当前轮正常完成后，提取最后一条 assistant 消息的纯文本作为完整最终回答，追加到设备同一滚动区；不再截断到 16 KiB；
- 电脑保留完整当前轮，按页提供给设备；设备端最多缓存两页，滚动时通过页面请求加载相邻历史页；
- 新一轮 `turn/start` 或聚焦会话切换时清空设备上的上一轮内容，只显示最新一轮；
- 在 DSH 内提供原生“设备控制台”面板，也保留本机管理页作为备用；
- 在电脑端通过 UDP 搜索设备，通过 TCP 主动连接设备；
- 在设备屏幕确认后建立配对，并在以后自动发现、带 token 重连；
- 通过设备端的 `unpair` 扩展远程解除设备配对；只有设备确认成功后才删除本机配对记录；
- 当前设备在线时，接管镜像会话的权限申请，让设备可以“允许一次”或“拒绝”；
- 当前设备在线且声明 `user-question-options` 能力时，接管镜像会话的普通选项问答，把问题和选项显示到设备，并把设备选择的结果返回给 DSH；
- 编辑/写入步骤完成后，向设备提供可选的增删行数统计（不发送文件内容或 diff 原文）；
- 当前设备在线且声明 `voice-input` 能力时，接收、校验并拼接设备上传的 WAV，在内存中交给本机 faster-whisper sidecar 识别，并把识别文本通过 `voice_result` 返回设备；sidecar 在第一次识别请求到来时按需惰性启动（使用现有 `start-whisper.ps1`），关闭时只用 `stop-whisper.ps1` 停止自己启动的实例；
- 当前设备在线且声明 `voice-input` 能力时，接受设备在用户确认后发送的普通 `prompt`，通过 DSH Host `sessionController.prompt` 以 `queue` 模式提交到当前聚焦、空闲的根会话，并在准入后立即回 `prompt_result`；
- 接收设备的“停止本轮”并映射为 DSH 的当前轮次取消。

插件不做：

- 设备端自行切换会话。设备只能显示插件当前镜像的那一个会话；
- 设备端主动连接电脑。协议 v5 中设备只监听，由电脑连接设备；
- 把电脑桌面截图或视频流送到设备；
- 转发隐藏思考正文、逐 token 流、完整终端输出、完整命令参数、工具结果、文件内容、diff 原文或图片；文件步骤只额外发送增删行数，审批弹窗仍按第 5.4 节携带必要的命令文本，因为用户必须据此决定是否允许；
- 处理无选项、带 `intent`（如计划审批/审批展示）、定时等待或需要自由文本输入的问答；这些留在桌面端。只有设备声明 `user-question-options` 且问题全部为普通选项问答时，插件才在设备上接管；选项问答本身不提供自由文本输入。语音输入和确认后的 prompt 是单独的 `voice-input` 可选通道，不能用来回答选项问答；
- 注册 Windows 服务、计划任务或开机自启项；
- “总是允许”、修改审批策略或修改沙箱权限预设；
- 在设备端编辑 DSH 会话历史、切换/选择会话或执行任意 DSH 方法；设备只能通过用户确认后的 `prompt` 提交一句普通输入，并由 DSH 的当前聚焦根会话接纳；
- 控制设备熄屏/唤醒、Wi-Fi 开关、蓝牙共存或电源策略；
- 多设备同时控制；当前只允许一个本机配对设备和一个认证连接；
- 保留或回放上一轮在设备上的内容；设备只保留当前轮的至多两页，电脑也不持久化到磁盘。

插件仍然依赖 DSH 的 Host 事件（`session/event`、`approval/request`、`user-questions/request`）、`user-questions` 正常问答链、`agent.cancel()` 接口和 Host `sessionController.prompt` 接口；语音识别依赖本机 `F:\PROJECT\HEI_MAO_POD_2\dsh-whisper` 中现有的 faster-whisper sidecar（只访问回环地址）。它从 DSH 的事件构建设备视图，不修改 DSH 本体或 sidecar 文件，也不从 Flash 回放历史。

设备侧最终只需要理解下面第 5 节的发现和消息类型，不需要理解 DSH 的会话、工具或 RPC 协议。

## 2. 安装与配置

### 2.1 通过 DSH 插件管理器

在当前 DSH Desktop 中：

1. 打开 **插件** 页面；
2. 选择 **添加插件** → **安装第三方插件**（或直接在主按钮打开的对话框中输入路径）；
3. 在本地目录/包名输入框中输入本目录的绝对路径；
4. 按提示安装，若 DSH 提示需要重启，请重启 DSH。

本包同时包含 Host 半侧和 Client 半侧。DSH 会从同一包的 `dsh.client` 声明加载浏览器半侧；安装、替换或升级插件后需要重启 DSH，才能让 Host 半侧、DSH 内控制台入口和“跟随当前聚焦会话”的 Client 半侧同时生效。

本目录没有 npm 依赖，也不需要构建步骤。不要修改 DSH 安装目录里的 `app.asar`。

参考绝对路径形式：

```text
F:\PROJECT\HEI_MAO_POD_2\CODE\HEI_MAO_POD2\dsh-device-bridge
```

实际路径以本目录为准。

如果之前安装过 `0.2.x`、`0.3.0`、`0.4.0`、`0.5.0`、`0.6.0`、`0.7.0`、`0.8.0`、`0.9.0`、`0.9.1`、`0.9.2` 或 `0.9.3`：`0.10.0` **仍使用协议 v5**，不再兼容 v4 及更早固件。电脑端请确认插件页版本显示 `0.10.0`。设备端最低仍是支持本文件 v5 协议的固件；`0.7.0` 的 v5 固件可以继续显示基础转录，但不会收到设备选项问答，行数统计也不会显示。`0.9.3` 的控制台测试按键只使用现有 v5 消息，不需要设备端改动。`0.10.0` 的语音输入和 `prompt` 是新的可选扩展：设备需要在成功握手结果中声明 `voice-input`，并实现 `voice_begin`/`voice_chunk`/`voice_end`/`prompt` 等 v5 消息后才能使用；未实现或未声明的旧 v5 设备仍可正常连接，插件不会向它发起语音识别，也会忽略它发来的语音消息。要启用编辑/写入行数、设备选项问答和语音/prompt，请按 [DEVICE_V5_OPTIONAL_FEATURES.md](./DEVICE_V5_OPTIONAL_FEATURES.md) 更新设备端（协议版本和 U4 发现版本不需要变化）。旧的 P4 `1.1.3` / U4 `1.0.5` 是 v3，v4 的 `0.6.0` 固件也不能使用。

### 2.2 配置

默认值即可工作。需要修改时，在启动 DSH 的环境中设置以下变量：

| 变量 | 默认值 | 说明 |
|---|---|---|
| `DSH_DEVICE_BRIDGE_DISCOVERY_PORT` | `47320` | 电脑发送 UDP 发现查询的目标端口；设备必须监听同一端口 |
| `DSH_DEVICE_BRIDGE_ADMIN_PORT` | `47322` | 本机管理页面端口；端口占用时会自动尝试后续端口 |
| `DSH_DEVICE_BRIDGE_DATA_DIR` | `<DSH_HOME>/device-bridge` | 本机配对记录和管理 URL 的目录 |
| `DSH_DEVICE_BRIDGE_PC_NAME` | 当前系统主机名 | 设备配对弹窗中显示的电脑名称；最多 64 字节 UTF-8 可打印文本 |
| `DSH_DEVICE_BRIDGE_WHISPER_DIR` | `F:\PROJECT\HEI_MAO_POD_2\dsh-whisper` | 本地 faster-whisper sidecar 目录；需包含现有 `start-whisper.ps1`、`stop-whisper.ps1`、`whisper_server.py`、`venv` 和模型目录。sidecar 固定监听回环地址 `127.0.0.1:9000`，插件不连接其他地址 |

旧版本的 `DSH_DEVICE_BRIDGE_HOST` 和 `DSH_DEVICE_BRIDGE_PORT` 不再使用：电脑不再监听设备 TCP 端口，设备 TCP 端口由设备在发现响应里公布。

语音 sidecar 的生命周期（`0.10.0`）：

- 插件加载时**不启动** sidecar，也不加载模型；第一次真正需要识别（收到并在校验完一个 `voice_end`）时才先请求 `GET /health`；
- 如果 `/health` 已经返回 `{"status":"ok"}`，插件视为用户或其它程序已经启动的实例，只使用它，并在插件退出时保持它运行；
- 如果 `/health` 不通，插件用 `powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File <目录>\start-whisper.ps1 -WaitSeconds 90` 启动 sidecar，并轮询 `/health`（连接/健康检查每次 2 秒超时）。启动脚本内部仍按现有逻辑写入 PID 文件并最多等待 90 秒；
- 如果插件自己启动过 sidecar，关闭插件时会调用同目录的 `stop-whisper.ps1` 停止它；如果没有启动过（或启动前已有健康实例），不会停止用户的实例；
- 没有 Windows 服务、计划任务或开机自启注册。DSH 异常崩溃时 sidecar 可能仍在运行，下一次插件启动会把它当作外部实例；需要时使用现有 `stop-whisper.ps1` 手动停止；
- 设备语音请求的插件总期限为 27 秒（设备侧是 30 秒），超过后返回 `voice_result.ok=false, code:"asr_timeout"`。启动脚本可能继续在后台预热模型，供之后的请求使用；
- 插件只记录 sidecar 状态、音频字节数、耗时和错误码，不把完整识别文本或 prompt 文本写进插件日志。现有 sidecar 自己会把识别文本写入其 `logs\whisper-server.log`（插件不修改 sidecar），该日志应按敏感数据保管。

`DSH_HOME` 未设置时通常是 `%USERPROFILE%\.dsh`（Windows）或 `~/.dsh`（Linux/macOS）。

插件启动后：

- DSH 左侧导航会加载插件提供的“设备控制台”入口；
- 备用管理页 URL 会写入 `<数据目录>/admin-url.txt`；
- DSH 日志里也会出现 `[dsh-device-bridge] local admin page: ...`；
- 不要把备用管理页 URL 或其中的 token 提供给设备；设备不需要访问管理页。

### 2.3 DSH 内设备控制台

安装并重启 DSH 后，左侧导航栏会出现 **设备控制台**（英文界面为 Device Console）。点击后，DSH 主区域显示插件自己的原生 React 页面。它不嵌入 iframe，也不打开新的浏览器页面。

控制台提供以下操作（其中测试按键仅在本控制台提供）：

- 查看当前镜像会话、运行状态和聚焦来源；
- 查看已配对设备、连接状态和上次失败原因；
- 搜索设备、按 IP 搜索，并直接点击“配对”；
- 解除配对；需要确认时在页面内显示确认区，不会弹浏览器 `confirm`；
- “仅删除本机记录”兜底操作；
- 查看电脑名称、局域网 IPv4 地址和发现端口；
- **设备测试**：设备已连接时，点击“测试按键”生成一轮模拟会话，覆盖用户消息、步骤、行数统计、权限审批、选项问答和最终回答分页；不调用真实模型、不消耗 token。测试中的选项弹窗需要设备声明 `user-question-options`。测试回合结束后画面会保留，点击“停止测试”返回正式会话；测试运行中，设备断开或设备端停止本轮也会结束测试。

控制台使用 DSH 已认证的同源 Host Fetch 路由（`/api/dsh-device-bridge/console/*`），不向浏览器暴露备用管理页的本地 URL/token。备用管理页仍然保留，作为控制台加载异常时的备用入口；测试按键只在本控制台提供。

打开这个控制台时，插件会**保留进入控制台之前的会话镜像**，不会把设备切到“没有活动会话”。切换到 Plugins/Settings 等其他全局面板时仍按原规则清除聚焦；关闭控制台后会重新按 DSH 主视图上报当前会话。这个例外只针对本插件自己的控制台页面。

如果左侧没有出现入口，先确认客户端插件已加载且 DSH 已重启；本入口依赖 DSH Desktop `0.2.2-rc.1` 的 Client slots、locale 和 sidebar 服务，DSH 升级后需要重新验证。

### 2.4 本机管理页（备用）

打开备用管理页会看到：

- **当前镜像会话**：当前 DSH 会话标题、运行状态和选择来源；
- **已配对设备**：本机保存的设备、地址、连接状态，以及“解除配对”和“仅删除本机记录”按钮；
- **搜索设备**：搜索按钮、发现到的设备列表，以及手动 IP 搜索输入框；
- **电脑信息**：本机名称、局域网 IPv4 地址和发现端口。

没有本机配对时，管理页首次打开会自动做一次搜索；也可以随时手动点击“搜索设备”。发现列表每 2 秒随页面刷新，但设备名称等信息只来自最近一次搜索响应。

“解除配对”会向设备发送 `unpair`，操作前必须让设备处于 DSH 监控模式、连接 Wi-Fi 并保持屏幕点亮未锁屏。设备返回成功后才会删除本机配对记录。失败时按钮可以重试，本机配对不会改变。“仅删除本机记录”是兜底操作，不通知设备；设备仍保留旧 token，之后会被 `already_paired` 拒绝，需要在设备上解除配对或清空 NVS，管理页和确认框都会给出这个警告。

### 2.5 数据文件

`<数据目录>` 中会生成：

- `pairings.json`：本机当前配对设备，包括设备 ID、名称、IP、TCP 端口、配对时间和 token。**token 以明文保存**，因为电脑每次重连必须把它发给设备；它只是免重复弹窗的简单凭据，不是加密密钥；
- `admin-url.txt`：本机管理页地址；
- `pairings.json.v1-*`：从旧版迁移时保留的旧配对文件。旧版本只保存 token 哈希，无法用于 v5，因此插件会保留它并要求重新配对；
- `pairings.json.corrupt-*`：仅在配对文件损坏并需要保留证据时出现。

不生成证书或私钥文件。插件不把会话内容、命令输出、审批文本、设备问答文本、语音 WAV、识别文本或设备 prompt 写入磁盘；语音 WAV 只在内存中拼接并发送给本机 sidecar。识别文本经设备用户确认提交后，会作为普通 DSH 用户消息进入会话，因此由 DSH 按自己的会话存储规则保存。sidecar 自身的 Python 日志、PID 文件和临时文件位于其目录 `dsh-whisper` 下，沿用其现有行为。

### 2.6 网络、发现与防火墙

- 电脑和设备必须在同一个可互通的 IPv4 局域网（或至少能相互路由到对方的单播地址）。
- 电脑向 UDP `47320` 发送查询。默认同时发往 `255.255.255.255` 和每个非回环 IPv4 网卡的子网广播地址；设备向查询来源单播回复。
- 有些 Wi-Fi、访客网络或路由器会屏蔽广播或开启 AP 隔离，此时管理页的“按 IP 搜索”仍可尝试单播 UDP 查询；设备需要处于 DSH 监控模式并监听 UDP `47320`。
- 设备需要接受电脑到 TCP `47321`（或设备在发现响应中公布的 `tcpPort`）的连接。设备端没有 Windows 防火墙；如果设备固件有自己的防火墙/连接数限制，要允许电脑的 TCP 连接。
- **电脑不监听局域网 TCP 端口**。Windows 防火墙不需要为设备开放 TCP 入站规则；但 Windows 防火墙可能阻止收到 UDP 查询回复，如果搜索失败，需要允许 DSH/Node 在专用网络上通信。
- 设备进入 DSH 监控模式后，在本机没有发现该设备，优先检查：设备是否真的处于 DSH 监控模式、Wi-Fi 是否连接、电脑和设备是否同一网段、AP 隔离、Windows UDP 入站策略。
- 如果网络广播被屏蔽但单播可通，可在管理页输入设备屏幕上显示的 IPv4 地址，点击“按 IP 搜索”。
- 路由器 AP 隔离和不同 VLAN 不是协议问题；不能仅靠软件修复。

## 3. 设备如何被搜索和配对

### 3.1 设备端状态

设备只有在 **已连接 Wi-Fi、处于 DSH 监控模式、屏幕点亮且未锁屏** 时才运行发现和监听；屏幕熄灭、锁屏、退出 DSH 监控模式或 Wi-Fi 断开时停止监听、关闭 TCP 连接、取消未处理的配对确认。不要因为进入休眠/退出模式而自动删除已有的配对 token。

| 设备状态 | UDP 发现 | TCP 监听 | 新配对确认 | 数据连接 |
|---|---|---|---|---|
| 非 DSH 监控模式、Wi-Fi 未连接、屏幕熄灭/锁屏，或监控页面不在前台 | 不应答 | 不监听 | 不弹窗 | 关闭并等待电脑重连 |
| 上述监听条件满足、未配对 | 应答 `paired:false`、`pairingOpen:true` | 监听 | 收到 `pair` 时弹窗 | 配对前无显示数据 |
| 上述监听条件满足、已配对 | 应答 `paired:true`、`pairingOpen:false` | 监听并接受 `auth` | 不弹窗；收到 `pair` 返回 `already_paired` | 电脑带 token 连接 |
| 退出 DSH 监控模式 | 停止应答 | 关闭监听并断开当前连接 | 取消弹窗 | 全部关闭；token 保留在 NVS |

额外要求：

- 电脑端在已配对设备暂时不响应时继续做后台 UDP 搜索，不会把“无响应/连接失败”当成永久错误，也不会请求配对弹窗。设备重新满足监听条件后，电脑用保存的 token 自动 `auth` 重连。
- 设备在满足监听条件时自动启动发现和监听；不需要用户按“允许被搜索”按钮。输入 Wi-Fi、进入 DSH 监控模式、点亮屏幕和解除锁屏共同决定是否在监听。
- 设备端不需要、也不应该主动连接电脑。配对成功后也由电脑负责下次连接。
- 设备只有一个 USB/屏幕使用者；同一时刻只处理一个配对弹窗。已有配对确认弹窗时，新的 `pair` 返回 `busy`。
- 配对确认完成后，设备立即离开可配对状态；以后只接受 `auth`。
- `pairingOpen:false` 或设备返回 `not_pairing` 是正常的“当前不能配对确认”状态，不是协议错误。电脑端的自动搜索/自动重连仍按离线状态处理。
- 如果设备主动“解除配对”，需要清除 NVS 中的 token 和电脑信息；如果此时有连接，关闭该连接；回到未配对状态，在屏幕点亮且监控页在前台时重新开放配对。电脑端的远程 `unpair` 扩展见第 3.5 节和第 5.9 节。

### 3.2 电脑端配对操作

1. 确认设备已连接 Wi-Fi、进入 DSH 监控模式、屏幕点亮、未锁屏，且监控页在前台。
2. 打开 DSH 左侧的“设备控制台”（或备用管理页）。
3. 点击“搜索设备”（没有本机配对时页面首次打开会自动搜索一次）。发现列表应显示设备名称、设备 ID、IP:TCP 端口，以及“可配对”状态。
4. 如果广播不可用，在设备屏幕上读取它的 IPv4 地址，输入“设备 IP”框，点击“按 IP 搜索”。
5. 点击设备行上的“配对”。电脑会生成一个新的随机 token，向设备的 TCP 监听端口发送 `pair` 请求。
6. 设备屏幕弹出配对确认框。弹窗必须显示电脑名称和来源 IP，并提供“同意/拒绝”。
7. 电脑端显示“等待设备确认”并轮询状态。设备同意后，电脑保存配对记录，发送 `welcome` 和当前视图；管理页显示“已连接”。
8. 如果设备拒绝、超时、已经配对或不在可配对状态，管理页显示上次失败原因。

电脑端同一时刻只允许一个已配对设备。要配对另一个设备，先在管理页“解除配对”（或使用明确提示风险的“仅删除本机记录”），并确认旧设备已经解除配对。

### 3.3 配对确认弹窗

设备端配对弹窗需要满足：

- 只在已连接 Wi-Fi、处于 DSH 监控模式、当前屏幕点亮且 DSH 监控页面处于前台时显示；
- 显示 `pair` 请求中的 `pcName` 和 TCP 来源 IP（名称是电脑自己上报的，不能当作已验证身份）；
- 必须由用户明确点击“同意”才保存 token 并发送 `pair_result.ok=true`；
- 点击“拒绝”发送 `pair_result.ok=false, reason:"denied"` 并关闭该 TCP 连接；
- 建议 60 秒无操作自动超时；如果 TCP 连接在确认前断开，必须关闭弹窗并且不保存配对信息；
- 同意时把 token、电脑名称和来源信息保存到 NVS；不要显示或日志输出 token；
- 同一时间只显示一个配对弹窗；已配对状态下不要因为收到 `pair` 弹窗；
- 设备没有“配对码”，也不需要用户输入任何数字。

电脑端等待配对的超时是 90 秒。设备应确保用户能看到弹窗；如果设备屏幕已熄灭，应该让本次配对失败而不是静默接受。

### 3.4 自动重连

电脑端保存了配对记录后：

- 如果当前没有 TCP 连接，电脑会在后台周期性地 UDP 搜索该设备；
- 设备满足监听条件（已连接 Wi-Fi、处于 DSH 监控模式、屏幕点亮未锁屏）并开始应答后，电脑会对 `deviceId` 相同的设备发起 TCP 连接，发送 `auth`；
- 设备验证 token 成功后返回 `auth_result.ok=true`，电脑发送 `welcome`、`reset` 和当前显示数据；
- 设备退出 DSH 监控模式、熄屏/锁屏、掉电或 Wi-Fi 断开后，旧连接关闭；电脑会继续后台搜索，设备重新满足监听条件时再自动连接；
- 重连不需要用户再次点击，也不需要设备重新弹窗；
- 如果设备报告已经不再配对，或者设备拒绝了保存的 token，电脑停止自动重连，管理页显示“需要重新配对”。这时可以在设备满足监听条件后使用“解除配对”清除本机记录；如果设备仍保存着旧 token，还需要在设备端解除配对。

电脑端管理页没有打开时，后台自动重连也在运行；但插件和 DSH 必须处于运行状态。

### 3.5 解除配对

配对是本机记录和设备 NVS 记录两端的状态。电脑主导的远程解除配对 `unpair` 在协议 v5 中继续保留。

#### 3.5.1 管理页“解除配对”流程

1. 确认设备已连接 Wi-Fi、处于 DSH 监控模式、屏幕点亮且未锁屏，并且网络可达。设备熄屏、锁屏或退出模式时会停止监听，远程解除会失败或离线。
2. 在管理页“已配对设备”卡片点击 **解除配对**。页面会提示上述条件；此时设备仍保留配对记录。
3. 电脑端按以下顺序发送请求：
   - 如果当前有已认证的活动连接，直接在该连接上发送 `unpair`；
   - 如果当前没有连接，暂停后台自动重连，先按现有 UDP 发现逻辑寻找保存的 `deviceId`（同时把 `pairings.json` 中保存的设备 IP 作为额外单播目标）；找到后使用发现响应里的地址，找不到时使用保存的 IP 和 TCP 端口；
   - 在找到的地址上打开一条临时 TCP 连接，发送 `unpair`（不先发送 `pair`/`auth`）。
4. 电脑读取 `unpair_result`，默认等待最多 8 秒（需求建议 5–10 秒）。设备也可以在当前连接或临时连接上先拒绝再关闭。
5. 设备返回 `ok:true`（包括设备已经未配对时的幂等 `ok:true`）后：
   - 电脑才删除/清空本机 `pairings.json` 的配对记录；
   - 清空内存中的活动设备状态，关闭本地 socket；
   - 停止后台自动重连；
   - 管理页显示“未配对”。
   - 如果设备在返回成功结果后主动关闭原来的已认证连接，电脑仍会保存成功结果并清理本地记录，不会因此重新自动重连。
6. 如果设备返回 `ok:false`、协议错误、`unsupported_type`、请求超时或连接失败，电脑**不会**删除本机配对记录；管理页显示失败原因，保留设备，允许重试。旧固件不支持 `unpair` 时不能被当作成功。
7. 重新让设备满足监听条件后，再点击“解除配对”重试即可。如果设备已经自行解除配对，`unpair` 也应返回幂等的 `ok:true`，电脑随即清除本地记录。

管理页提示和确认框会要求“设备已连接 Wi-Fi、处于 DSH 监控模式、屏幕点亮、未锁屏”。设备端的 `unpair` 实现只在监听 TCP 时（尤其是屏幕点亮未锁屏）才会响应；熄屏或锁屏时连接会失败或超时，这是预期行为。

#### 3.5.2 兜底：“仅删除本机记录”

管理页保留一个次要的 **仅删除本机记录** 兜底操作：

- 它只删除本机 `pairings.json` 中的配对记录并关闭本地连接，**不通知设备**；
- 设备仍保留旧 token，之后仍处于已配对状态；再次配对新电脑会被设备返回 `already_paired`，需要先在设备上“解除配对”或清空 NVS；
- 管理页的按钮说明和确认框都会明确警告这个后果（包含 `already_paired`）；
- 只在设备损坏、离线且暂时无法远程解除，或需要紧急清理本机数据时使用。

#### 3.5.3 设备端解除、电脑数据丢失与兜底

- 设备端仍必须提供自己的“解除配对”入口，用于电脑不在、设备需要换电脑或电脑本地配对记录丢失的情况；
- 电脑端安装目录或数据目录被删除/重置后，设备仍保留旧 token；电脑需要重新发现、配对，或先用设备端解除配对；
- 设备端解除配对会清除 token/电脑信息并关闭当前连接；如果电脑之后仍保存旧记录，会在下次发现时看到 `paired:false`，并停止自动重连，等待用户用“解除配对”清除本机记录；
- 电脑端主动解除成功后，设备不需要再运行任何清理操作。

## 4. 跟随 DSH 当前聚焦会话

- 本包自带一个很小的 DSH Client 插件（`lib/client.js`）。它读取 DSH 的会话列表 store 和主面板状态 store：
  - 当主面板是会话界面时，取得 `retainedBy.mainView > 0` 的那个会话；
  - 当主面板切到 Plugins/Settings 等全局面板，或者没有会话被选中时，报告“没有聚焦会话”；
  - **例外**：主面板切到本插件自己的“设备控制台”时，Client 不上报清空，Host 继续保留进入控制台前的会话镜像；离开控制台后恢复正常聚焦上报；这个例外不会让设备继续显示已经不存在的会话；
  - 会话选择或主面板状态变化时，Client 通过 DSH 已认证的 Host 精确 Fetch 路由 `/api/dsh-device-bridge/focus` 报告；不需要设备参与，也不需要握手或额外密码。
- Host 收到聚焦报告后，以它为准选择当前根会话：
  - 聚焦会话是当前存活的 root agent 时，立即切换镜像并发送 `reset`；
  - 聚焦会话是冷会话、尚未激活、或 subagent 视图时，设备暂时显示“没有活动会话”；当该 ID 对应的 root agent 出现时再自动切换；
  - 聚焦会话是空闲根会话时仍镜像它，设备显示标题和 `idle`；
  - 直接提示词、后台调度、Goal 注入、工具事件和其他会话的运行状态都不会把视图从聚焦会话移开。
- 设备不能切换会话，也不会收到会话列表。设备的正常会话切换只由电脑端 DSH 界面的聚焦状态触发；设备控制台“测试按键”的临时测试会话是例外。
- 如果没有收到任何 UI 聚焦报告（例如 headless DSH、没有 Web 界面、Client 半侧未加载或版本不兼容），Host 会退回旧的回退规则：跟随最近一次收到人类文字提示词的根会话；如果还没有提示词，则选择最近活跃的根会话。DSH 控制台或备用管理页的“当前镜像会话 → 选择来源”会显示当前是“DSH 界面当前选中的会话”还是“回退选择”。
- 如果同时打开多个 DSH Web 界面或浏览器窗口，它们都会向同一个 Host 报告聚焦状态；当前实现以最后收到的一次报告为准。DSH Desktop 单窗口使用时不存在这个问题。
- 只跟踪 **root agent**，不跟踪 subagent 作为独立会话；subagent 的工作会体现在父会话的工具调用和结果中。聚焦到 subagent 视图时，设备不会把父会话当作替代品显示。
- 设备控制台“测试按键”运行期间，插件会临时把设备视图切到模拟测试会话；真实 DSH UI 的焦点报告会先暂存，停止测试后再应用最近一次报告。这个临时切换不是 DSH 会话状态，也不改变 DSH 主视图的当前会话。
- 当前聚焦会话的**新一轮任务开始时**，电脑发送 `reset`，设备立即丢弃上一轮的缓存页面；聚焦会话变化、设备重连或插件重载时也会发送 `reset`。`reset` 只带当前页数/最新页号，页面内容由设备按需请求；设备没有持久历史。
- 电脑保留当前轮的完整用户消息、所有步骤和完整最终回答，并按页提供给设备。当前轮的页面数可以超过两页；设备只保留当前浏览页和相邻页，最多两页，滚动到边界时向电脑请求上一页/下一页。用户消息显示在本轮开头，完整最终回答追加在本轮末尾。
- 新一轮任务以 DSH `turn/start` 为边界；若插件漏掉了该事件，但看到更大的 turn 号，也会将其视为新一轮并发送 `reset`。旧 turn 号的迟到事件不会重绘当前屏幕。
- 直接用户消息从 `agent/inbox/spliced`（target=next-turn）和 `user/message`（source.kind=user）提取；time-context、system 注入和其他非 human 消息不显示。`agent/inbox/spliced` 在 `turn/start` 之前给出提示词，因此用户消息能稳定排在本轮步骤之前；直接 `user/message` 用于缺失 inbox 事件时补入，并避免重复显示。多个排队的直接用户消息按顺序显示，中间留一个空行。
- 插件只从它开始观察之后的事件构建当前轮，不读取/回放过去的完整会话日志作为补历史。因此插件启动前已完成或正在进行的那一轮，设备不会自动补齐此前的步骤和答案。

设备上的“停止”映射到 DSH 当前轮次取消，参数与桌面端停止按钮一致：取消当前轮次，但保留待处理 inbox 中的排队消息。它不是进程暂停，也不回滚已经执行的工具操作；如果 DSH 中还有排队工作或目标自动续行，后续状态仍以 DSH 实际事件为准。

## 5. 设备协议 v5

> 协议版本和插件版本是两回事：这里是设备 JSON 协议的 `v: 5` 和 `protocol: "dsh-device-bridge/5"`；DSH 版本是 `0.2.x`；插件版本是 `0.10.0`。v5 把当前轮改为**分页转录**：电脑保留完整 prompt/步骤/最终回答，设备只缓存最多两页，通过 `page_request` 抓取相邻页面；不再使用 v4 的 `final_answer_*` 和 256 行截断。DSH 内的原生控制台入口由 `0.7.0` 引入。`0.8.0` 保持协议 v5 不变，新增的能力是可选扩展：编辑/写入行数统计（`step.diff`）和设备选项问答（`open_question`/`close_question`/`question_answer`，由设备在握手结果中声明 `user-question-options` 后启用），完整接入见 [DEVICE_V5_OPTIONAL_FEATURES.md](./DEVICE_V5_OPTIONAL_FEATURES.md)。`0.9.0` 新增、`0.9.3` 调整节奏的设备控制台测试按键是仅在电脑端生成的模拟会话，不增加设备消息、能力声明或协议版本。`0.10.0` 的 `voice-input` 新增语音上传/prompt/结果消息，详见 5.10；它仍是协议 v5 的可选扩展。

### 5.1 角色、端口和分帧

- **UDP 发现**：电脑是查询方；设备在 UDP `47320` 监听并回复。
- **TCP 连接**：设备是 TCP 服务器，默认监听 `47321`；电脑是 TCP 客户端。
- 设备在发现响应的 `tcpPort` 字段中公布实际 TCP 端口。电脑始终使用该端口，不要假设一定是 `47321`。
- 电脑端不在局域网上监听设备 TCP 端口；本机管理页仍然只绑定 `127.0.0.1`。
- 没有 TLS/DTLS、证书、对端身份验证或传输加密。
- 每个 TCP 帧由：

```text
4 字节无符号大端长度 N
N 字节 UTF-8 JSON 对象
```

组成。`N` 最大 `8192`。JSON 必须是对象，不能是数组或裸字符串。长度不合法、JSON 非法或消息不是对象时，接收方应发送 `error` 并关闭连接。双方都应限制自己的接收缓冲和发送帧长度。

所有发现和 TCP 消息都包含：

```json
{ "v": 5, "type": "..." }
```

`v` 当前固定为 `5`。版本不符时发送 `unsupported_protocol` 并关闭连接。

### 5.2 UDP 发现

电脑向 UDP `47320` 广播（默认还会发往每个本地 IPv4 网卡的子网广播地址）：

```json
{
  "v": 5,
  "type": "discover",
  "protocol": "dsh-device-bridge/5",
  "nonce": "0a1b2c3d4e5f60718293a4b5"
}
```

设备向查询来源单播回复：

```json
{
  "v": 5,
  "type": "announce",
  "protocol": "dsh-device-bridge/5",
  "nonce": "0a1b2c3d4e5f60718293a4b5",
  "deviceId": "dev-01",
  "deviceName": "HEI MAO POD",
  "tcpPort": 47321,
  "paired": false,
  "pairingOpen": true
}
```

字段：

- `nonce`：原样回传查询中的字符串。电脑用 12 字节随机数生成，设备不能改；
- `protocol`：固定 `dsh-device-bridge/5`；
- `deviceId`：设备稳定 ID，匹配 `^[A-Za-z0-9._:-]{1,64}$`；建议使用芯片 MAC 或产品序列号；
- `deviceName`：1–64 字节 UTF-8 可打印文本；
- `tcpPort`：1–65535，设备实际 TCP 监听端口；
- `paired`：设备 NVS 中是否已有配对；
- `pairingOpen`：此刻是否允许显示新配对确认；只有未配对、Wi-Fi 已连接、处于 DSH 监控模式、监控页在前台、屏幕点亮且未锁屏时才可为 `true`。

要求：

- 设备只在满足监听条件（DSH 监控模式 + Wi-Fi 已连接 + 屏幕点亮未锁屏）时响应发现；屏幕熄灭、锁屏、退出模式或 Wi-Fi 断开时必须停止响应和监听。
- 设备必须响应广播查询，也必须在收到发往 UDP `47320` 的单播查询时回复，以支持电脑端“按 IP 搜索”。
- 发现响应只发给查询来源的地址和端口，不要广播回复。
- 已配对设备在满足监听条件时仍必须响应发现，`paired:true`、`pairingOpen:false`；这是电脑自动重连的基础。熄屏/锁屏/退出模式后它停止监听，电脑会把这段时间当作正常的离线搜索。
- 未配对但当前不能弹窗时，必须返回 `paired:false`、`pairingOpen:false` 或不回应；绝不能返回可配对状态。
- `pairingOpen:false` 或 `not_pairing` 是正常状态，不是协议错误；电脑端不会因为没有可用配对而报协议错误。
- 电脑使用收到 UDP 数据包的源 IP 作为设备地址，不信任任何额外的 IP 字段。
- 配对/认证成功或解除配对后，下一次发现响应必须反映新的 `paired`/`pairingOpen` 状态。
- 电脑会在以下两种情况发送发现：管理页手动/自动搜索；已配对且当前没有连接时的后台自动重连搜索。设备不需要主动广播自己的存在。
- 设备不回应 UDP 查询时，电脑继续后台周期性搜索；这不能被当作设备固件错误或永久失败。

### 5.3 TCP 连接与握手

设备监听 TCP 端口。电脑打开连接后，**第一条 TCP 消息必须由电脑发送**。设备在收到 `pair` 或 `auth` 前不要发送显示数据。

连接后的流程：

```text
电脑 TCP 连接设备
  ↓
电脑发送 pair（新配对）或 auth（已有配对）
  ↓
未配对且允许：设备弹窗（pair 的情况）
  ↓
设备发送 pair_result 或 auth_result
  ↓
若成功，电脑发送 welcome
  ↓
电脑发送 reset（清空设备上的旧页缓存；只带 pageCount/latestPage）
  ↓
设备发送 page_request，抓取 reset.latestPage（及滚动所需的相邻页）
  ↓
电脑发送 page_begin → 一个或多个 page_items → page_end
  ↓
电脑发送 update（upsert_step，带 step.page，用来更新已加载页面中的步骤）
  ↓
新步骤页成立时电脑发送 view_meta；设备在需要时请求新页
  ↓
本轮正常完成后，电脑发送 view_meta 宣告新的最终回答页面；设备按需请求
  ↓
后续 update / open_approval / ping / page_request 等
```

#### 首次配对 `pair`

电脑发送：

```json
{
  "v": 5,
  "type": "pair",
  "token": "电脑生成的随机token",
  "pcName": "DESKTOP-PC"
}
```

字段：

- `token`：电脑生成的 32 字节随机数，base64url 编码（约 43 个字符）；设备按不透明字符串保存，不要显示、不需要解释；
- `pcName`：电脑名称，最多 64 字节 UTF-8 可打印文本，用于弹窗。

设备在满足条件时弹窗；用户确认并保存 token 后，发送成功结果：

```json
{
  "v": 5,
  "type": "pair_result",
  "ok": true,
  "deviceId": "dev-01",
  "deviceName": "HEI MAO POD",
  "features": ["user-question-options"]
}
```

失败：

```json
{
  "v": 5,
  "type": "pair_result",
  "ok": false,
  "reason": "denied"
}
```

建议的 `reason`：

| reason | 含义 |
|---|---|
| `denied` | 用户在设备上拒绝 |
| `timeout` | 弹窗超时 |
| `already_paired` | 设备已经配对 |
| `not_pairing` | 当前不允许新配对（未配对但屏幕熄灭、页面不在前台或未进入可配对状态） |
| `busy` | 已有一个配对确认正在等待 |
| `invalid_request` | token 或 pcName 不合法 |

成功后设备应保存 `pair_result` 发出时的配对状态；电脑在收到成功结果后立即保存本机配对，然后发送 `welcome`。如果设备发送成功结果后电脑断开，设备已经处于已配对状态，需要用户从设备 UI 解除配对才能重新配对。

#### 已有配对重连 `auth`

电脑发送：

```json
{
  "v": 5,
  "type": "auth",
  "token": "之前配对时保存的token",
  "pcName": "DESKTOP-PC"
}
```

设备验证通过：

```json
{
  "v": 5,
  "type": "auth_result",
  "ok": true,
  "features": ["user-question-options"]
}
```

失败：

```json
{
  "v": 5,
  "type": "auth_result",
  "ok": false,
  "reason": "auth_failed"
}
```

- `not_paired` 可用于设备当前没有配对时；
- 认证失败后设备应关闭 TCP 连接；电脑也会关闭；
- 认证成功时不弹窗，不改变 NVS；
- 设备只在满足监听条件时接受 `auth`。熄屏、锁屏、退出 DSH 模式或 Wi-Fi 断开时连接会被关闭、监听停止；电脑继续后台搜索，等设备恢复监听后会自动带 token 重连。
- 设备返回 `auth_result.ok=false` 或 `not_paired` 时，电脑不能把它当作成功；如果本机仍有记录，管理页会显示需要重新配对。
- `features` 是可选字符串数组，在成功的 `pair_result` / `auth_result` 中声明设备支持的可选能力；当前插件识别 `"user-question-options"`。插件在每条连接上重新读取，缺失或未知项不影响基础 v5 功能；没有 `"user-question-options"` 时所有问答留在桌面端。旧 PC 会忽略该字段。设备应在两种成功结果中都带上自己的支持列表；这也是 `0.8.0` 新增问答的唯一能力开关，不改变协议版本。详见 [DEVICE_V5_OPTIONAL_FEATURES.md](./DEVICE_V5_OPTIONAL_FEATURES.md)。

#### 连接替换与超时

- 设备同一时刻只允许一个电脑认证连接。已经有认证连接时，收到新的 `auth` 并验证成功后，可以用新连接替换旧连接（先完成新连接认证，再关闭旧连接）；不通过认证的连接不能替换旧的已认证连接。
- 设备收到 `pair` 时如果已经配对，返回 `pair_result.ok=false, reason:"already_paired"`，不要弹窗。
- 设备收到 `auth` 时如果未配对，返回 `auth_result.ok=false, reason:"not_paired"`。
- 未完成配对的连接上收到显示/审批/停止消息，返回 `error`（`auth_required`）并关闭。
- 建议配对弹窗 60 秒超时；电脑端等待 `pair_result` 最多 90 秒，等待 `auth_result` 最多 10 秒。超时后电脑会关闭连接。
- 配对确认期间 TCP 断开，设备必须关闭弹窗、不保存 token。
- 设备收到 TCP 连接后，如果一直没有收到 `pair` 或 `auth`，可以设置自己的握手超时（建议 10 秒）并关闭。

#### `welcome`

电脑在 `pair_result` 或 `auth_result` 成功之后发送：

```json
{
  "v": 5,
  "type": "welcome",
  "protocol": "dsh-device-bridge/5",
  "pcName": "DESKTOP-PC",
  "heartbeatSec": 15,
  "maxFramePayload": 8192,
  "approvalTakeover": true
}
```

- `token` 不在 `welcome` 中；它在配对时已经由电脑发给设备；
- 设备应检查 `protocol`；`heartbeatSec` 是电脑的 ping 周期；
- 电脑在 `welcome` 之后立即发送 `reset`（只带当前 `pageCount`/`latestPage`，不带页面内容）；设备随后按需发送 `page_request` 获取当前页面；
- 设备收到 `welcome` 后进入“已连接显示”状态。如果长时间没有收到 `welcome`，可以关闭连接（建议 10 秒）。

### 5.4 当前一轮：分页转录、步骤与最终回答

设备只显示当前聚焦会话的**最新一轮**。电脑保留这一轮的完整内容：

- 新的直接用户消息（放在本轮最前面）；
- 所有模型“思考”和工具步骤（不再有 256 行上限）；
- 该轮正常完成后的完整最终回答（不再有 16 KiB 上限）。

电脑把这些内容排成有序的**页面**。设备最多保留两页，滚动到当前页边界时向电脑请求相邻页；因此无论这一轮多长，设备内存只与两页内容有关。

页面容量固定为：

- 每页最多 `128` 个步骤条目；
- 每页最多 `160` 个条目（步骤条目 + 文本片段合计，用于约束设备端条目元数据内存）；
- 每页最多 `8192` 字节文本（用户消息文本、最终回答文本和命令摘要文本都计入；摘要文本也受此上限约束）；
- 每个文本片段（text item）最多 `1024` 字节；页面内可以包含多个文本片段和步骤条目；
- 用户消息、步骤和最终回答都可以跨多页；最终回答**总是从新的一页开始**，所以所有步骤页在最终回答到达后保持不变；
- 页面按从本轮开头到结尾的顺序编号，从 `0` 开始。页面一旦存在，索引不会因为追加步骤或最终回答而改变（除重新 `reset`）。

电脑在 `turn/start`（新一轮任务开始）、切换聚焦会话、重连或插件重载时发送 `reset`。`reset` 清空上一轮全部页面、当前审批/设备问答和旧会话状态。

#### `reset`

```json
{
  "v": 5,
  "type": "reset",
  "seq": 1,
  "session": { "title": "修复构建脚本" },
  "binding": "32位十六进制字符串",
  "runState": "running",
  "turn": 12,
  "pageCount": 3,
  "latestPage": 2,
  "approval": null,
  "question": null,
  "serverTime": 1798125964197
}
```

- `reset` 表示：**清空设备上的当前轮全部页面、页面内容缓冲、当前审批/设备问答和旧会话状态**，再使用本消息的 `session`/`binding`/`runState`/`turn`/`pageCount`/`latestPage`/`approval`/`question`；
- `session` 为 `null` 表示电脑端当前没有可镜像会话；此时 `pageCount` 必须为 `0`、`latestPage` 为 `null`；
- `binding` 是该会话当前绑定的不透明字符串，可为 `null`。设备在 `stop`、`page_request` 中必须原样回传最近一次 `reset` 的 `binding`；
- `runState` 是 `running` 或 `idle`；
- `turn` 是当前 DSH 轮次号（非负整数）或 `null`（还没有任何轮次）。设备用于丢弃其他轮次的迟到消息，也用于判断页面请求是否过期；
- `pageCount` 是当前轮已有的页面总数（非负整数）；`latestPage` 是 `pageCount - 1`，没有页面时为 `null`；
- `reset` **不携带页面内容**。设备清空缓存后，应请求 `latestPage`（以及滚动所需的相邻页）；如果 `pageCount == 0`，不需要请求；
- `approval` 通常是 `null`；如果当前有一个等待中的设备审批，它会是下面定义的审批对象；
- `question` 通常是 `null`；如果当前有一个等待中的设备选项问答，它会是下面定义的问答对象。审批和选项问答共用同一个阻塞提示队列，因此 `approval` 与 `question` 不会同时是非空对象；未实现 `user-question-options` 能力的设备永远只会收到 `question: null`；
- 设备必须把 `reset` 当作完整状态重建，不能保留旧页面、旧步骤、旧审批/问答或旧最终回答；旧 `turn`/旧 `binding` 的页面请求和页面传输必须丢弃；
- `serverTime` 是电脑当前时间（毫秒）；设备可以用于调试，不需要把本地时间改得与电脑一致。

#### `update`

```json
{
  "v": 5,
  "type": "update",
  "seq": 2,
  "ops": [
    {
      "op": "upsert_step",
      "step": {
        "id": "tool:call_00_DU60SKWyHxl9eZA1otyJ7721",
        "label": "运行命令",
        "state": "running",
        "durationMs": 0,
        "detail": "Run the test suite",
        "page": 0
      }
    }
  ]
}
```

`ops` 按数组顺序应用。v5 支持的视图 op：

| op | 字段 | 说明 |
|---|---|---|
| `upsert_step` | `step` | 按 `step.id` 更新已缓存页面中的步骤；`step.page` 指明所属页面。缓存中没有该页时忽略本条（请求该页时会得到当前状态） |
| `set_title` | `title` | 更新当前会话标题（`title` 为 1–160 字节的纯文本） |
| `set_run_state` | `state` | `running` 或 `idle` |
| `open_approval` | `approval` | 打开/更新一个审批弹窗；与 `open_question` 共用队列 |
| `close_approval` | `id`、`outcome` | 关闭指定审批；`outcome` 为 `allowed`、`denied`、`cancelled` 或 `delegated` |
| `open_question` | `question` | 打开/更新一个设备选项问答；仅在设备声明 `user-question-options` 后出现；与 `open_approval` 共用队列 |
| `close_question` | `id`、`outcome` | 关闭指定设备问答；`outcome` 为 `answered`、`cancelled` 或 `delegated` |

v5 不再使用 `remove_step`、`set_omitted_steps`，也不再使用更早的 `upsert_item` / `remove_item`。如果收到，忽略即可；设备必须按顺序应用已认识的 op。新的步骤页成立时，电脑会另外发送 `view_meta`；步骤行本身的变化（运行中 → 完成/失败/取消）只通过本 `update` 发送，不重发整页。

`seq` 从每次新认证连接（或替换旧连接的新认证连接）开始从 1 递增。`ping`、`welcome`、`ack`、`error` 不计入该序号；`view_meta`/`page_*` 也不占用这个 `seq`。设备可以用来做调试检查，但 TCP 本身已经保证顺序。

#### `view_meta`

页面结构或最终回答文本发生变化、但不会通过 `upsert_step` 完整表达时，电脑发送：

```json
{
  "v": 5,
  "type": "view_meta",
  "binding": "32位十六进制字符串",
  "turn": 12,
  "pageCount": 3,
  "latestPage": 2,
  "changedPages": [2]
}
```

- 当前步骤页因新增步骤而占满并产生新页时，`changedPages` 包含新页号；
- 本轮正常完成后，最终回答总是从新页开始；所有新增回答页都在 `changedPages` 中；
- 电脑可能合并连续变化；设备必须以 `turn`/`binding` 校验，旧轮或旧绑定直接丢弃；
- 设备如果缓存了 `changedPages` 中的页面，必须将其作废（当前页正显示时按策略立即重新请求）；没有缓存的页面不需要动作；
- 若设备正在跟随最新页且 `pageCount` 增加，应请求新页；若用户正在向上阅读历史页面，不应强行拉回最新页，可在界面提示有新内容；
- `changedPages` 可以为空数组，设备无操作。

#### 页面读取：`page_request` / `page_begin` / `page_items` / `page_end`

设备按需请求一个页面：

```json
{
  "v": 5,
  "type": "page_request",
  "binding": "32位十六进制字符串",
  "turn": 12,
  "page": 1
}
```

- `page` 是从 0 开始的页面索引；同一时刻建议只保持一个正在传输的页面请求；
- `binding`、`turn` 必须来自最近一次 `reset`，用于阻止旧轮页面混入；
- 电脑响应一页数据，可能拆分到多个不超过 8192 字节的帧：

```json
{ "v": 5, "type": "page_begin", "binding": "...", "turn": 12, "page": 1, "pageCount": 3, "latestPage": 2 }
```

```json
{ "v": 5, "type": "page_items", "binding": "...", "turn": 12, "page": 1, "items": [ { "kind": "text", "role": "answer", "text": "第一段……" } ] }
```

```json
{ "v": 5, "type": "page_end", "binding": "...", "turn": 12, "page": 1 }
```

- 一页会先发 `page_begin`，再发一个或多个 `page_items`，最后发 `page_end`；`page_items` 中的 `items` 按顺序累加。设备必须能暂时缓冲当前接收的页，收到 `page_end` 后才原子替换对应缓存页；未收完整的新页不得显示。
- 当前设备只缓存最多两页。接收中的页面也占用页面缓冲；为保持“最多两页”，设备应在请求新页前根据当前滚动位置选择要被替换的旧页，不能额外长期保存第三页。
- 校验 `page_begin.pageCount` 与当前视图；如果该页号已经越界或 `turn`/`binding` 不匹配，丢弃本次传输并请求正确页面。
- 若索引不存在或请求过期，电脑回复错误：

```json
{ "v": 5, "type": "page_error", "binding": "...", "turn": 12, "page": 99, "code": "invalid_page" }
```

`code` 可能是 `invalid_page`、`stale_view`、`no_session`、`invalid_request` 或 `send_failed`。设备丢弃并可根据当前 `view_meta` 重新请求（`send_failed` 表示该页未能完整发送，也不要把半页显示出来）。

#### 页面、步骤和文本条目

`page_items.items` 里的条目按顺序渲染，支持两种类型：

```json
{ "kind": "text", "role": "user", "text": "请帮我检查这个项目" }
```

```json
{
  "kind": "step",
  "id": "think:12:4",
  "label": "思考",
  "state": "running",
  "durationMs": 1200,
  "page": 0
}
```

文本条目的 `role` 只有两种：

- `user`：直接用户消息文本（在页面流最前面；多个排队的直接用户消息之间有一个空行）；
- `answer`：最终回答文本（在页面流最后面，从新页开始）。

单个文本条目的 `text` 不超过 1024 字节；一个完整用户消息/最终回答可能由多个文本条目、跨多页组成。设备必须按顺序拼接同一角色的文本内容，不要在每个文本条目之间自动插入空行/标题。time-context、system 注入和中间 assistant 文本不包含在页面中。

步骤条目中的 `page` 是该步骤所在页（与 `upsert_step.step.page` 一致）。设备用 `id` 更新已缓存页面里的同一条目；新步骤在已缓存页末尾新建；`page` 不在缓存中的步骤更新直接忽略。步骤包含：

- `id`：不透明字符串，设备只用于匹配更新；长度不超过 96 字节；
- `label`：已经本地化的中文步骤名，最多 48 字节；设备按原样显示；
- `state`：`running`、`done`、`failed` 或 `cancelled`；
- `durationMs`：非负整数，单位毫秒。`running` 时是本地计时器种子，最终更新给出最终耗时；
- `detail`：可选，只有“运行命令”类步骤且工具调用带 `description` 时出现，最多 200 字节，已经单行化；
- `diff`：可选，仅成功完成的编辑/写入类步骤在插件拿到应用后的 diff 或写入内容后出现；格式为 `{ "added": 非负整数, "removed": 非负整数 }`。步骤运行中、失败结果，或没有 diff 元数据的编辑结果不带此字段。插件不发送文件内容或 diff 原文；
- `page`：所属页面索引。

设备不需要发送步骤确认或逐行 ACK；TCP 顺序和帧边界已经足够。步骤行不包含命令正文、参数、工具结果或推理正文；`detail` 是命令文本例外，`diff` 只是增删行数，不包含文件内容。

设备显示格式（插件只给字段，格式由设备实现）：

```text
已完成 思考 2.4s
已完成 运行命令 2s：
            Run the test suite
运行中 思考 1.2s
失败 修改文件 0.8s
已完成 修改文件 5.0s：+2 -3
已取消 运行命令 0.4s
```

- 状态映射固定为：`running` → “运行中”、`done` → “已完成”、`failed` → “失败”、`cancelled` → “已取消”；
- 有 `detail` 时第一行末尾加冒号，摘要另起一行并缩进（建议 2 个汉字宽度或 12px 左右；次要颜色/更小字号），格式如上；没有 `detail` 时不要加冒号，也不要生成第二行；
- 摘要行适用于运行中、已完成、失败、已取消四种状态，显示 `detail` 原文；不要在摘要行重复状态、步骤名或耗时；
- 有 `diff` 时显示新增/删除行数，保持 DSH 的颜色语义：`+added` 为绿色，`-removed` 为红色；具体位置和排版由设备端决定；
- 耗时格式建议：小于 60 秒显示秒（保留一位小数，去掉末尾 `.0`；不足 0.1 秒可显示 `0.0s`）；达到 60 秒显示 `1m05s` 这类分秒格式；达到 1 小时显示 `1h02m`；
- 设备在显示 `running` 行时至少每 100–250 ms 刷新一次本地计时；不要为计时修改协议或向电脑请求更新。

#### 最终回答

最终回答只在当前轮 `turn/end` 且电脑判定为正常完成后，作为一组新的 `role: "answer"` 页面加入当前轮。不再有 v4 的 `final_answer_begin`/`final_answer_chunk`/`final_answer_end`，也没有 16 KiB 截断或答案缓冲上限。

- 电脑发送 `view_meta`，`latestPage` 指向最后一页，`changedPages` 列出新增回答页；
- 设备按页面请求读取；即使回答很长，也通过普通页面分页滚动，不新增页面或弹窗；
- 最终回答总是从新的页面开始，保留步骤页不被改写；用户消息、全部步骤和完整最终回答都在同一滚动区；
- 新一轮 `reset` 立即清空所有旧页面、缓存、审批和设备问答。不会显示半截答案，也不会保留上一轮内容。

最终回答是纯 UTF-8 文本，设备不需要解析 Markdown；换行和代码块内容按原样保存。简单 Markdown 换行可能因为显示宽度而由设备本地换行，内容不丢失。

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

#### 设备选项问答对象

设备在成功握手的 `pair_result`/`auth_result` 中声明 `"features": ["user-question-options"]` 后，当前镜像会话中满足条件的普通选项问答会通过 `reset.question` 或 `update` 的 `open_question` 下发；同一时刻与审批共用队列，最多一个阻塞提示。未声明该能力时，设备不会收到这组消息。

```json
{
  "id": "uq_0123456789abcdef0123456789abcdef",
  "questions": [
    {
      "id": "q1",
      "header": "请选择",
      "question": "采用哪种方式继续？",
      "detail": "可选的补充说明",
      "multiSelect": false,
      "options": [
        { "label": "继续", "description": "按当前计划继续" },
        { "label": "停止", "description": "结束当前轮次" }
      ]
    }
  ]
}
```

- `id` 是本次问答的标识，设备回答时原样回传；`questions[].id` 是问题标识；
- 只发送普通阻塞式、每个问题至少有一个选项、且没有 DSH `intent` 的问答；定时问答、无选项问答和带 `intent` 的问答留在桌面端；
- `header`、`detail`、`options[].description` 可选；`multiSelect` 表示是否允许多选；不需要也不存在自由文本输入框；
- 最多 `8` 个问题、每个问题最多 `16` 个选项、整个对象序列化后最多 `6000` 字节（UTF-8）；超过限制的问答留在桌面端；
- 设备回答必须是完整答案批次：每个问题一项，`selected` 为选项 `label` 数组；`multiSelect` 为 `false` 时最多一个；空数组表示明确跳过；不允许重复 label；不得发送 `custom` 字段；
- 成功后电脑把答案作为 DSH `ask_user_question` 的结果，并发送 `close_question`；当前问答无效/过期时电脑返回 `invalid_question_answer`/`stale_question`。完整的接入语义见 [DEVICE_V5_OPTIONAL_FEATURES.md](./DEVICE_V5_OPTIONAL_FEATURES.md)。

### 5.5 设备发给电脑的请求、回答与按键消息

页面请求：

```json
{
  "v": 5,
  "type": "page_request",
  "binding": "最近一次 reset 中的 binding",
  "turn": 12,
  "page": 1
}
```

- 只请求当前轮存在且 `binding`/`turn` 与最近 `reset` 一致的页面；旧轮或旧会话的请求会收到 `page_error`；
- 同一时刻建议只保留一个正在传输的页面请求；不需要请求 ID，响应中的 `binding`/`turn`/`page` 已足以对应请求；
- 在认证前发送 `page_request` 时，设备应收到 `auth_required` 并关闭连接（与 v4 对其他显示类消息的处理一致）；
- 电脑不会主动推送整页内容，只发送 `reset`/`view_meta` 等元数据和步骤更新；页面内容由设备按需请求。

审批决定：

```json
{
  "v": 5,
  "type": "approval",
  "id": "ap_……",
  "decision": "allow"
}
```

`decision` 为 `allow` 或 `deny`。它只对应当前等待中的那个审批 ID，并且只生效一次。电脑接受后会发送一条 `close_approval`（`outcome` 为 `allowed`/`denied`）；如果 ID 已过期、已被其他路径处理或不存在，电脑发送 `error`（常见为 `stale_approval`）。

设备应在点击后立即禁用两个按钮，等待 `close_approval` 或 `error`；不要在断线重连后自动重放审批决定。

设备选项问答回答：

```json
{
  "v": 5,
  "type": "question_answer",
  "id": "uq_……",
  "answers": [
    { "id": "q1", "selected": ["继续"] }
  ]
}
```

- 仅在设备声明了 `user-question-options` 且当前有对应 `question.id` 的活动问答时发送；
- `answers` 为问答对象中的每个问题各提供一项，顺序不限；`selected` 必须是该问题下发的选项 `label` 数组；空数组表示跳过该问题；
- `multiSelect` 为 `false` 时 `selected` 最多一个；为 `true` 时可多个；不允许重复 label；
- 不发送 `custom` 字段；设备端不支持自由文本答案；
- 电脑校验通过后发送 `close_question`（`outcome: "answered"`）并把答案交给 DSH。无效答案返回 `error`（`invalid_question_answer`）且当前问答保持活动；过期/未知 ID 返回 `stale_question`。完整规则见 [DEVICE_V5_OPTIONAL_FEATURES.md](./DEVICE_V5_OPTIONAL_FEATURES.md)。

停止本轮：

```json
{
  "v": 5,
  "type": "stop",
  "binding": "最近一次 reset 中的 binding",
  "requestId": "stop-001"
}
```

`requestId` 是设备生成的请求标识（最多 96 字节），电脑在 `ack` 中回显。电脑发送：

```json
{
  "v": 5,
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

`ok=true` 只表示取消请求已被接受，不表示已经停稳。设备应以之后收到的 `set_run_state`/`reset`、步骤状态和最终回答为准。停止当前轮次与桌面端停止按钮一致：排队输入会保留；如果 DSH 继续处理排队内容，设备会继续收到事件。

设备也可以发送：

```json
{ "v": 5, "type": "pong", "t": 1798125964197 }
```

`t` 可选，电脑会忽略它。任何合法设备消息都会刷新连接活跃时间。

设备声明 `voice-input` 后还可以发送 `voice_begin`/`voice_chunk`/`voice_end` 上传语音，以及发送用户确认后的 `prompt`。这些消息只在当前已认证连接上生效；完整字段、结果和错误码见第 5.10 节。

### 5.6 心跳

电脑每 15 秒发送：

```json
{ "v": 5, "type": "ping", "t": 1798125964197 }
```

设备必须回复 `pong`（或发送其他合法消息）。连续约 45 秒没有任何设备数据，电脑会主动断开连接；当 TCP 连接已被明确关闭时，电脑会更快发现。心跳超时或连接关闭后，电脑会把当前设备相关的待审批/待回答问答退回桌面端。

设备侧也应实现对应的接收超时：约 45 秒没有收到电脑任何合法帧时，可以关闭连接，等待电脑重新搜索/重连。`welcome` 中的 `heartbeatSec` 表示电脑发送 ping 的周期。

### 5.7 错误与超时

电脑可能向设备发送：

```json
{ "v": 5, "type": "error", "code": "stale_approval", "message": "this approval is no longer pending" }
```

设备需要识别的主要电脑端错误：

- `invalid_approval`：审批请求 ID 缺失/非法；
- `invalid_decision`：审批决定不是 `allow`/`deny`；
- `stale_approval`：审批已过期或被其他路径处理；
- `invalid_question`：设备问答 ID 缺失/非法；
- `invalid_question_answer`：问答答案批次校验失败；当前问答仍保持活动；
- `stale_question`：问答已过期、已关闭或不是当前活动问答；
- `unsupported_protocol`、`unsupported_type`：协议不符合预期。

`unpair` 扩展的失败态由 `unpair_result.ok=false` 的 `reason` 表达（`auth_failed`、`invalid_request`、`internal`）；设备也可能对不支持的旧固件返回 `error` 或直接关闭连接，电脑都按失败处理，详见 5.9。

设备可能在握手阶段向电脑发送 `error`；电脑会把它当作握手失败原因。设备也可以返回 `pair_result`/`auth_result` 的 `ok:false` 和 `reason`。

设备应实现的一般协议错误：

- `unsupported_protocol`：`v` 不是 5；
- `auth_required`：认证前收到页面请求/显示/审批/设备问答/停止消息；
- `unsupported_type`：未知消息类型；
- `invalid_frame_length`、`invalid_json`、`invalid_message`、`protocol_error`：帧解析失败；
- `internal`：设备内部错误；
- `invalid_device_id`、`invalid_device_name`、`invalid_request`：握手字段不合法。

帧错误、协议版本错误和认证失败通常都应关闭连接。`stale_approval`/`invalid_decision` 针对的是仍保持认证的连接；设备应关闭对应审批弹窗并且不自动重试。

### 5.8 重连与状态一致性

- 每次新的成功握手都从电脑发送 `welcome` → `reset` 开始；设备必须用 `reset` 替换整个本地视图，清空页面缓存，然后按 `pageCount`/`latestPage` 请求当前页面。电脑不会在 `reset` 后自动重发已有步骤或最终回答内容。
- 设备断线后，之前显示的页面、步骤、最终回答以及审批/问答都可能过期；不要把它们当作实时状态继续显示。
- 电脑或 DSH 重启后，电脑使用配对记录中的 token 重新发现并 `auth`；设备不主动连接。
- 设备重新满足监听条件（DSH 监控模式 + Wi-Fi 已连接 + 屏幕点亮未锁屏）后，应恢复 UDP 发现和 TCP 监听；电脑后台搜索会在数秒内重新连接。
- 设备替换同一电脑的旧连接时，新连接会收到当前 `reset`；如果当时有等待中的审批或设备问答，`reset.approval`/`reset.question` 会带上它。
- 设备不需要、也不应该缓存完整会话历史到 Flash。

### 5.9 远程解除配对（`unpair`）

`unpair` 在协议 v5 中是必需行为；`v` 为 5。任何不处理 `unpair` 的旧固件都会在管理页解除配对时失败并保留本机配对记录，绝不能被当作成功。

电脑发送：

```json
{
  "v": 5,
  "type": "unpair",
  "token": "pairings.json 中保存的 token"
}
```

设备返回：

```json
{
  "v": 5,
  "type": "unpair_result",
  "ok": true
}
```

或：

```json
{
  "v": 5,
  "type": "unpair_result",
  "ok": false,
  "reason": "auth_failed"
}
```

设备允许在以下任一种 TCP 连接上处理 `unpair`：

1. **当前已认证的活动连接**：设备先验证 token；成功后清除配对记录，返回 `unpair_result.ok=true`，并关闭连接（包括当前已认证连接）。
2. **新打开的临时 TCP 连接**：电脑连接设备 TCP 端口后，第一条消息就是 `unpair`，不需要先发送 `pair` 或 `auth`；设备验证 token 后返回结果并关闭临时连接。旧设备固件如果不支持这种免认证临时连接，可能返回 `auth_required`、`unsupported_type`、其他 `error`，或者直接关闭；电脑都按失败处理，不会删除本机配对。

规则：

- `token` 由设备对照 NVS 中保存的配对 token 校验；不匹配返回 `unpair_result.ok=false, reason:"auth_failed"`。
- 设备已经未配对时，`unpair` 应返回 `ok:true`（幂等成功）；电脑只在收到 `ok:true` 时删除本地记录。不要用其他消息形态表示成功。
- `invalid_request`：请求字段/格式无效；`internal`：设备内部错误；两者都是失败，电脑保留本机配对。
- 设备在没有满足监听条件时不会监听；此时电脑的连接会失败或等待 `unpair_result` 超时，电脑同样保留本机配对并显示错误。
- 旧固件只支持基础 v3 或 `unpair` 缺失时，返回 `error`（例如 `unsupported_type`/`auth_required`）、协议错误或静默关闭都不能被当作成功。电脑只有收到 `unpair_result.ok=true` 才会删除本地记录。
- 设备收到成功解除后应清除 NVS 中的 token/电脑信息、把 `paired` 置为 false，并关闭连接；如果当前有活动认证连接，也应对该连接执行成功结果并关闭它。
- 电脑端的 `unpair_result` 等待时间默认 8 秒（构造参数可调，需求范围 5–10 秒）；`unpair` 成功后的本地清理和失败保留逻辑见第 3.5 节。
- `unpair` 不要求 `pairingOpen:true`，也不要求设备接受新的配对；它只需要设备处于监听状态。设备已配对时必须校验 token；设备已经未配对时返回幂等 `ok:true`。

### 5.10 语音输入与设备 prompt（`voice-input` 扩展，0.10.0+）

语音输入和 `prompt` 是协议 v5 的可选扩展，协议版本、发现版本、分帧格式和现有握手字段都不变。设备必须在成功握手的 `pair_result` / `auth_result` 的 `features` 中声明：

```json
{ "features": ["voice-input"] }
```

插件只处理**当前认证的活动连接**发来的这两类消息。不是当前连接、未认证或没有声明 `voice-input` 的语音消息会被忽略；旧版本固件无需实现本节。`prompt` 在未声明能力时返回 `unsupported`（见 5.10.2）。旧连接或非当前连接的 `prompt` 被忽略。

#### 5.10.1 上传语音

设备先发 `voice_begin`，再按 `seq` 顺序发 `voice_chunk`，最后发 `voice_end`。示例：

```json
{
  "v": 5,
  "type": "voice_begin",
  "id": "voice-1",
  "format": "wav_mulaw",
  "sampleRate": 16000,
  "channels": 1,
  "bits": 8,
  "durationMs": 1000,
  "bytes": 16044,
  "chunks": 3
}
```

```json
{ "v": 5, "type": "voice_chunk", "id": "voice-1", "seq": 0, "data": "UklGR..." }
```

```json
{ "v": 5, "type": "voice_end", "id": "voice-1", "chunks": 3, "bytes": 16044 }
```

- `format` 必须是 `wav_mulaw`，`sampleRate=16000`、`channels=1`、`bits=8`；`durationMs` 只用于日志，不能用来反推字节数；插件不把 `durationMs` 作为校验依据；
- `bytes` 是**整个 WAV**的字节数，包含 44 字节 WAV 头；最大为 `44 + 16000 * 15 = 240044`；
- `chunks` 为 1–45；按 `seq` 顺序拼接每个 chunk 解码后的字节得到完整 WAV；
- 每个 `data` 是独立的标准 Base64 字符串，带 `=` 填充，最多解码为 `5376` 个原始字节（最多 7168 个 Base64 字符）；不是把整个 WAV 一次性 Base64 后切字符；
- 最后一个 chunk 可以很短，也可以为零字节（`data: ""`）；`chunks`、`voice_end.chunks` 和实际块数必须一致，总字节数必须等于 `voice_begin.bytes`；
- `id` 必须匹配 `voice-<数字>`，最长 64 字节。插件按 id 和当前连接分别跟踪上传；
- 插件不对 `voice_chunk` 发送逐块 ACK，只在 `voice_end` 之后回一条 `voice_result`。设备应缓存结果并匹配 `id`；
- 只收到 `voice_begin` 和部分 `voice_chunk`、长期没有 `voice_end` 时，插件在 8 秒无新帧后丢弃该上传（5–10 秒范围内），不会启动识别；同一连接上新的 `voice_begin` 会先丢弃旧上传以及旧的识别在途状态；连接关闭也会丢弃；
- 设备不需要，也不能发送 `voice_cancel` 来取消上传。设备在本地取消录音或断开连接即可。

插件要求完整 WAV 符合标准的 44 字节 RIFF/WAVE 头：`RIFF` 长度、`WAVE` 标记、`fmt ` 块长度 16、格式码 7（μ-law）、单声道、16000 Hz、8-bit、`data` 块长度和实际字节数一致。格式/字段错误、`seq` 缺失/重复/乱序、拼接头与 `voice_end` 的 `bytes`/`chunks` 不一致、无法解码的 Base64、WAV 头或数据长度错误，都会在 `voice_end` 之后返回：

```json
{
  "v": 5,
  "type": "voice_result",
  "id": "voice-1",
  "ok": false,
  "code": "invalid_audio",
  "message": "音频数据无效"
}
```

成功时：

```json
{
  "v": 5,
  "type": "voice_result",
  "id": "voice-1",
  "ok": true,
  "text": "请帮我检查一下项目的构建脚本"
}
```

- 成功 `text` 已去除首尾空白，必须非空、是有效 UTF-8、且不超过 1024 个 UTF-8 字节；插件不会回显原始音频或完整日志；
- 设备必须按 `id` 匹配结果；插件不会对每一块回包。设备已经取消或 id 不匹配的结果应忽略；
- `voice_result` 错误可能使用以下 `code`（`message` 为简短中文，最多 127 字节；设备可直接显示 `message`）：

| `code` | 当前中文 `message` | 含义 |
|---|---|---|
| `invalid_audio` | `音频数据无效` | 上传、序列、字节数或 WAV 格式校验失败 |
| `asr_unavailable` | `语音识别服务不可用` | 本地 sidecar 启动失败、连接失败或不可用 |
| `asr_timeout` | `语音识别超时` | 27 秒总期限到（包括按需启动 sidecar 的等待） |
| `asr_failed` | `语音识别失败` | sidecar HTTP/结果错误或识别文本无法解析 |
| `empty_text` | `没有识别到语音` | 识别结果为空 |
| `text_too_long` | `识别文字过长` | 识别文本超过 1024 个 UTF-8 字节 |

`unsupported` 预留给设备能力不匹配；当前插件对未声明 `voice-input` 的语音消息直接忽略，不发送 `voice_result`。设备应忽略不认识的错误码，显示 `message`（若为空则显示 `code`）。

#### 5.10.2 提交设备 prompt

设备在用户**确认**语音识别结果后发送：

```json
{ "v": 5, "type": "prompt", "id": "prompt-1", "text": "请帮我检查一下当前项目的构建状态" }
```

- 只接受当前认证、已声明 `voice-input` 的连接；否则返回 `unsupported`；
- `id` 必须匹配 `prompt-<数字>`，最长 64 字节，插件在结果中原样回显；
- `text` 必须非空、有效 UTF-8、不超过 1024 个 UTF-8 字节；只有空白的文本视为无效；
- 提交前检查：当前镜像有有效的根 agent、当前会话 id 和 binding；该 agent 必须空闲（`agent.status !== "running"`）；当前没有由本插件持有的等待中审批/选项问答；设备测试没有在运行；同一个连接没有另一个 prompt 正在等待结果或提交；
- 只有这些条件都满足，插件才调用 DSH Host 的 `sessionController.prompt`，以 `mode: "queue"` 把设备确认的文本作为**普通用户消息**提交给当前聚焦的根会话；不切换会话、不创建会话、不直接操作 DSH RPC/工具、不注入系统消息或 shell 命令。设备端应在发送前让用户确认最终文本，插件按收到的原文本提交（保留首尾空白）；
- 插件在 Host 接口接受消息后立即回 `prompt_result.ok=true`，不等待模型/turn 完成；之后设备通过正常的 `update` / `session/event` 流程看到该轮内容。插件不会因为这个 `prompt` 手动发送 `reset` 或 `update`；
- 同一个 `prompt` id 在连接内重复出现时，插件缓存并重放已处理结果，不会再次提交；重复的**在途** id 不会生成第二条提交，原请求的结果到达后回一条；不同 id 在前一个 prompt 仍在途时返回 `agent_busy`；
- 设备在一个 prompt 结果返回前断开时，插件中止等待的 Host 调用并丢弃状态，不会向已断开的连接发送迟到结果；
- 插件总期限为 8 秒（设备侧等待 10 秒），超时返回 `submit_failed`。DSH Host 的接纳调用可能已经在超时前发生，但设备收到失败时应检查真实会话状态，不要在没有用户确认的情况下自动重发。

成功：

```json
{ "v": 5, "type": "prompt_result", "id": "prompt-1", "ok": true }
```

失败：

```json
{
  "v": 5,
  "type": "prompt_result",
  "id": "prompt-1",
  "ok": false,
  "code": "agent_busy",
  "message": "当前会话正在运行"
}
```

| `code` | 当前中文 `message` | 含义 |
|---|---|---|
| `unsupported` | `设备不支持语音输入` | 连接没有 `voice-input` 能力，或 prompt id 格式不合法 |
| `no_session` | `没有可用的活动会话` | 当前没有有效的根 agent/session/binding |
| `agent_busy` | `当前会话正在运行` | 当前 agent 正在运行，或同一连接有另一个 prompt 在途 |
| `approval_pending` | `当前有等待中的审批或选项问答` | 本插件当前有等待中的阻塞提示 |
| `test_running` | `设备测试正在进行中` | 设备控制台测试按键正在运行 |
| `invalid_text` | `文本无效或过长` | 文本为空、只有空白、非法 UTF-8 或超过 1024 字节 |
| `submit_failed` | `提交任务失败` | Host `sessionController.prompt` 不可用、拒绝或 8 秒内未完成 |

**安全与隐私：** 设备上传的 WAV 在内存中拼接后才发给本机回环 sidecar；插件不把 WAV 写入本机磁盘，也不把识别文本或 prompt 文本作为常规日志输出。识别文本会按设备上的用户确认进入 DSH 会话；DSH 会按自己的规则保存会话消息。sidecar 自身的日志行为见 6.3。

## 6. 阻塞式交互（审批与设备选项问答）接管语义

审批（`approval/request`）和设备选项问答（`user-questions/request`）共用设备提示队列：同一时刻设备最多显示一个阻塞提示，待审批/问答按到达顺序排队。设备不在线或不具备对应能力时，请求走 DSH 正常桌面链。

### 6.1 审批

- 设备通过 TCP 连接和保存的 token 认证，并且当前镜像会话有审批请求时，插件在 DSH 的 `approval/request` waterfall 中**先于桌面 Web 转发器**处理该请求。插件不调用 `next()`，因此桌面端不会收到这个审批事件，也就**不会弹出桌面审批弹窗**。这不是“先显示桌面弹窗再关闭”，而是设备在线时直接由设备接管，避免两个入口同时可点击。
- 设备离线、没有当前会话、审批不属于镜像会话、审批上下文不完整，或插件把请求退回桌面时，插件调用 `next()`，桌面端恢复原来的行为。
- 设备断线或切换当前会话时，插件会把设备持有的等待中/排队中的审批交给正常 DSH 应答链（`next()`），不会自动允许或自动拒绝。
- 成功停止当前轮次时，待审批随轮次取消以 `cancelled` 结束，不转到桌面端。
- 插件被卸载/重载时，设备持有的待审批以 `cancelled` 结束，不调用桌面应答链；这样卸载流程不会被一个刚弹出的桌面审批无限阻塞。此时同样不会自动允许。
- 如果设备提交决定时该审批已经过期或已经被其他路径处理，电脑会返回 `stale_approval`。
- 只有 `allowed-once` 会被提交给 DSH；不会发送“总是允许”。`deny` 映射为 `rejected`。
- 如果某个插件也以更高优先级拦截 `approval/request`，它可能先于本插件处理请求；当前默认 DSH 配置不包含这样的插件。升级 DSH 或添加审批类插件后需要重新验证。
- 这条路径依赖 DSH 的 `approval/request`、`session/event` 和 `agent.cancel()` 行为。插件声明兼容 DSH `0.2.x`，不保证未来 DSH 版本继续兼容。

### 6.2 设备选项问答

- 只有设备在成功握手的 `pair_result`/`auth_result` 中声明 `features: ["user-question-options"]`，插件才会接管普通选项问答。未声明、设备离线、请求不属于当前镜像会话、问题带 DSH `intent`（计划审批/审批展示）、带 `wait.timed`、没有选项、选项数据超限或提示无法装入单帧时，插件调用 `next()`，请求保留在 DSH 桌面链。
- 插件在 DSH 的 `user-questions/request` waterfall 中先于桌面 Web 转发器处理可接管的请求；接管时不调用 `next()`，因此桌面端不会同时显示问答卡片（与审批接管相同）。设备端只收到问题和选项，没有自由文本输入通道。
- 问题批次可以包含多个问题和 `multiSelect` 问题；插件要求设备一次回传完整答案批次（每个问题一项，`selected` 为选项 label 数组；空数组表示明确跳过），并校验 ID、label、单/多选限制和 `custom` 字段。校验失败时当前问答保持活动；ID 过期时返回 `stale_question`。
- 设备断线、切换当前会话或解除配对时，等待中/排队中的问答交给正常 DSH 桌面回答链；成功停止当前轮次或插件卸载时按取消处理（拒绝等待中的问答），不会自动选择，也不会转到桌面端。审批与问答共享队列，停止/卸载会同时取消该队列中的交互。
- 设备回答成功后，插件把答案作为 `ask_user_question` 工具结果返回给 DSH，并发送 `close_question`。设备端回答只在此设备能力已声明且问答仍等待时有效。
- 该路径依赖 DSH `0.2.x` 的 `user-questions/request` waterfall、`session/event` 和 `user-questions` 服务行为；DSH 升级后需要重新验证。完整接入见 [DEVICE_V5_OPTIONAL_FEATURES.md](./DEVICE_V5_OPTIONAL_FEATURES.md)。

### 6.3 设备语音输入与 prompt 提交语义

- **设备端职责**：采集麦克风、以 16 kHz/单声道/8-bit μ-law 编码、生成标准 44 字节 WAV 头、按 5376 字节分块并逐块 Base64、实现上传状态机；识别结果在设备屏幕上由用户确认后才发送 `prompt`。插件不控制录音、录音按键、设备 UI 或音频电平。
- **sidecar 接口**：插件只访问本机 `http://127.0.0.1:9000` 的 `GET /health` 和 `POST /v1/audio/transcriptions`。识别请求是多部分表单，包含 `file`（WAV 音频）、`language=zh`、`response_format=json`；插件不发送 `prompt` 或 `model` 字段。sidecar 返回的 JSON 中 `text` 必须是非空、有效 UTF-8 且不超过 1024 字节，插件去除首尾空白后返回设备。
- **sidecar 生命周期**：见 2.2。它只在收到一个完整并通过校验的语音上传后、真正要识别时才检查/启动。启动脚本的 90 秒等待长于一次语音请求的 27 秒总期限；请求超时时设备会收到 `asr_timeout`，启动过程仍可能继续，后续语音请求可以复用它。插件不注册服务或自启项。
- **并发**：上传组装和 Host prompt 提交都是异步的，不阻塞网络读循环、心跳、审批/问答或其它设备消息。每个连接独立维护语音上传/识别和在途 prompt；断开连接时丢弃并中止相关工作。
- **DSH Host 提交路径**：插件在 `apply` 中通过 `ctx.inject(['sessionController'], ...)` 取得 DSH Host 的会话控制器服务，提交时调用 `ctx.sessionController.prompt(request, signal)`。请求形状是 `{ requestId, sessionId, mode: "queue", content: [{ type: "text", text }] }`，其中 `requestId` 由插件生成、`sessionId` 是当前镜像绑定的根会话，`mode: "queue"` 对应正常的下一条用户输入（并非 steer/系统指令）。该 Host 方法会构造普通 `user-rpc` 用户消息，解析/复用目标 Agent，并在 Agent 接纳输入后返回 `{ accepted: true }`；插件不直接构造用户消息、不调用内部工具、不手工发送 `reset`/`update`，也不等待 turn 完成。服务注入成功时插件日志会输出 `DSH prompt submission route ready`，可用它确认 Host 的 `sessionController` 已就绪。
- **准入检查**：插件在调用前确认当前设备在线且声明 `voice-input`、当前镜像存在根 Agent、当前会话 id 和 binding、Agent 空闲、当前无本插件等待中的审批/问答、且不在设备测试中；此外同一连接同一时刻只接受一个在途 prompt。错误码和中文消息见 5.10.2。Host 方法返回的 `session/agent-busy`/`session/not-found` 等错误会映射为对应错误码；服务不存在、其它 Host 失败或 8 秒未返回则映射为 `submit_failed`。
- **隐私**：插件不会把 WAV 写入磁盘，也不会把完整识别文本或 prompt 文本作为常规日志输出；只记录状态、id、字节数/字符数、耗时和错误码。注意 DSH 会像保存其它用户输入一样保存最终 prompt，而现有 sidecar 自己仍会把识别文本写到其 `logs\whisper-server.log`；这些日志应按敏感数据管理，插件不修改 sidecar。
- **DSH 兼容性**：这条路径依赖 DSH Desktop `0.2.2-rc.1` 中 `@deepseek-ai/dsh-api-session-controller` 提供的 Host `sessionController.prompt` 接口及 Agent 接纳行为。DSH 升级后必须重新验证；如果未来接口变化，插件会以 `submit_failed` 明确失败，不会退回猜测性的直接 RPC 或修改会话状态。

## 7. 给设备端 agent 的实现清单

> v5 页面协议的完整设备侧改造需求（数据模型、缓存/滚动算法、协议校验、显示细节和验收清单）见 [DEVICE_V5_REQUIREMENTS.md](./DEVICE_V5_REQUIREMENTS.md)。本节是协议实现要点；两处如有冲突，以本文第 5 节和该需求文档中的 v5 规则为准。`0.8.0` 新增的编辑/写入行数和设备选项问答、`0.10.0` 新增的语音输入和设备 prompt 都是协议 v5 的可选扩展，接入说明见 [DEVICE_V5_OPTIONAL_FEATURES.md](./DEVICE_V5_OPTIONAL_FEATURES.md)；下面不重复这些扩展的 UI 细节，设备端可自行决定呈现方式。

1. **模式生命周期**

   - 设备连接 Wi-Fi、进入 DSH 监控模式、屏幕点亮且未锁屏时启动：
     - UDP 发现响应器（UDP `47320`，监听所有局域网 IPv4 接口/`0.0.0.0`）；
     - TCP 监听（默认 `47321`，同一时间只允许一个已认证电脑连接）。
   - 屏幕熄灭、锁屏、退出 DSH 监控模式时，立即关闭 UDP/TCP、断开当前电脑连接、取消未处理的配对确认；保留 NVS 中的配对信息。
   - Wi-Fi 断开时关闭监听和连接；重新满足“Wi-Fi + DSH 模式 + 亮屏未锁屏”后再恢复。
   - 不要在普通页面、熄屏/锁屏或未连接 Wi-Fi 时开放配对/连接端口。
   - 条件恢复时，电脑会在后台发现它并用 token 自动重连；设备不需要主动连接电脑。

2. **UDP 发现响应器**

   - 解析 `discover`；校验 `v`、`type`、`protocol`、`nonce`；
   - 向查询来源单播回复 `announce`，字段见 5.2；
   - `pairingOpen` 仅在“未配对 + 监控页在前台 + 屏幕点亮未锁屏 + Wi-Fi 已连接”时为 `true`；
   - 已配对时 `paired:true`、`pairingOpen:false`，在满足监听条件时仍然响应查询；
   - 所有监听条件不满足时不响应 UDP、不监听 TCP；电脑会把这段时间视为正常离线并继续后台搜索；
   - 支持广播查询和设备 IP 上的单播查询，因为电脑有“按 IP 搜索”；
   - 不要主动广播自己的存在，只响应查询即可。

3. **TCP 服务端与握手**

   - 设备是 TCP server，电脑是 TCP client；设备不要主动连接电脑；
   - 第一条消息由电脑发送；支持 `pair`、`auth` 和 `unpair`；
   - `unpair`（扩展）：可在当前已认证连接上接收，也可在临时新连接上作为第一条消息接收（不要求先 `pair`/`auth`）；已配对时校验 token，成功后返回 `unpair_result.ok=true`，清除 NVS 中的 token/配对信息并关闭连接；已经未配对时返回幂等 `ok=true`；token 不对返回 `unpair_result.ok=false, reason:"auth_failed"`；字段非法/内部错误返回 `invalid_request`/`internal`；
   - `pair`：只有在未配对且 `pairingOpen` 时才弹窗；用户同意后保存 token 再发 `pair_result.ok=true`；拒绝/超时/不可配对时返回对应的 `pair_result`；弹窗必须包含电脑名称和来源 IP；一次只允许一个；
   - `auth`：校验 token；成功发 `auth_result.ok=true`；失败发 `auth_result.ok=false` 并关闭；
   - 成功握手后，等待并解析电脑的 `welcome`、`reset`、`view_meta`、`page_begin`/`page_items`/`page_end`、`page_error`、`update`；电脑在 `welcome` 后立即发送 `reset`；
   - 设备按需向电脑发送 `page_request`；电脑不会在 `reset` 后自动重发已有页面；
   - 连接需要支持一方断开后继续监听，等待电脑自动重连；
   - 新的已认证连接可以替换旧的已认证连接；未认证连接不能替换。配对确认期间 TCP 断开要取消弹窗且不保存 token。

4. **配对和 token**

   - token 由电脑在 `pair` 中生成并发送；设备只在用户同意后保存；
   - token 存 NVS，不能显示在屏幕上或写入日志；不需要加密/哈希（如果要存哈希也可以，但必须能在设备端校验，不能影响 PC 重连）；
   - 配对成功后把设备标记为已配对，并把 `pcName` 保存；之后只接受 `auth`，不再接受 `pair` 的新配对；
   - 设备 UI 必须提供“解除配对”；解除时清除 token、电脑信息和配对标志，关闭当前 TCP 连接，并在可配对条件下重新开放配对；
   - 电脑发送的 `unpair` 成功时走同样的清理（清 NVS、清配对标志、关闭连接），并返回 `unpair_result.ok=true`；
   - 设备没有“配对码”输入框；也不需要知道电脑的 IP 或端口，电脑每次自己连接。

5. **分页转录、显示与心跳**

   - `welcome` → `reset` 后维护 `title`、`runState`、`turn`、`pageCount`、`latestPage`、`approval`、`binding`；清空所有页面缓存，然后请求当前 `latestPage` 和滚动所需的相邻页；
   - `reset` 清空当前轮全部页面、已显示最终回答、旧审批/设备问答和旧会话状态；`view_meta` 更新 `pageCount`/`latestPage`、作废 `changedPages` 对应缓存；`update` 按顺序应用 `upsert_step`/`set_title`/`set_run_state`/审批与设备问答操作；
   - 步骤 `step` 新增可选 `detail` 和必需的 `page`：`upsert_step` 只应用到缓存中的 `step.page`；该页不在缓存时忽略；新步骤的完整内容在请求该页时得到；`detail` 用于命令摘要行；
   - 页面由 `page_begin` → 一个或多个 `page_items` → `page_end` 组成；每个 `page_items` 中的条目按顺序拼接；收完 `page_end` 后才原子替换页面缓存；页面内的文本条目按 `role`（user/answer）顺序拼接显示；
   - 设备最多只缓存两页（包含接收中的页面）；滚动到边界时请求上一页/下一页并淘汰远处页面；非法/过期页面请求按 `page_error` 丢弃；不得显示半截页面；
   - 用户消息（`role:"user"`）显示在本轮开头；全部步骤按顺序显示；最终回答（`role:"answer"`）以新页追加在本轮末尾，完整显示，不能截断到 16 KiB；
   - 步骤行格式为“状态 步骤名 耗时”，状态中文映射和耗时格式见第 5.4 节。有 `detail` 时第一行末尾加冒号，摘要另起一行缩进显示；没有 `detail` 时不加冒号、不占第二行。`running` 行用设备本地单调时钟递增；
   - 最终回答到达前可以显示已有步骤；新页到达而用户正在最底部时跟随最新页；用户向上阅读历史时不要强行拉回，显示“有新内容”提示；新一轮 `reset` 必须清空旧页面并跳到新轮；
   - 重连时只保留当前轮，不重放旧轮；电脑不会自动推送页面内容，设备按新 `reset` 重新请求；
   - 只对当前 `approval.id` 响应；`close_approval` ID 不匹配时忽略；`error.stale_approval` 关闭当前审批，不自动重发；
   - 回复电脑的 `ping`，并实现接收超时；断线后显示离线，不要把旧 `runState` 当作实时状态；
   - 电脑的 `reset` 可能因为新一轮开始、设备重新进入模式或电脑重启而到来；设备不需要缓存完整历史。

6. **页面请求与按键**

   - 设备在滚动或收到新的 `view_meta` 时向电脑发送 `page_request`；一次只保持一个页面传输，按 `page_begin`/`page_items`/`page_end` 组装；
   - 配对确认弹窗：只用“同意”和“拒绝”；不提供由设备输入配对码的入口；
   - 审批弹窗：只用“允许本次”和“拒绝”；点击后禁用按钮，等待 `close_approval` 或错误；
   - 停止按钮：只在 `runState == "running"` 且有 `binding` 时可用；发送 `stop` 后显示“正在停止”，等待 `ack` 和后续状态；
   - 不提供会话列表、会话切换或发送任意命令的入口。只有设备实现 `voice-input` 后，才提供语音输入；识别文本必须由用户在设备上确认后作为普通 prompt 提交，不能自动提交，也不能用于回答选项问答；
   - 应用层不应重放已经提交的审批决定或停止请求。

7. **屏幕、网络与设备资源**

   - 设备按当前电源策略在屏幕熄灭/锁屏/退出 DSH 监控模式/Wi-Fi 断开时停止 UDP 和 TCP 监听，并关闭当前连接；不需要为保持电脑重连而维持这些资源。电脑端后台搜索会继续，设备重新亮屏解锁并满足监听条件后自动用 token `auth` 重连；
   - 配对弹窗只在“已配对？否 + 监控页在前台 + 屏幕点亮未锁屏 + Wi-Fi 已连接”时出现；本版本不要求设备为配对请求新增唤醒源。熄屏时允许遥控的情况不能出现；如果设备选择点亮屏幕，需要在设备端自行实现并验证；
   - 设备侧收到审批时是否点亮屏幕，由设备电源策略决定；本插件不控制背光、休眠或屏幕唤醒，也不会改变现有锁屏/触摸行为；
   - 不要在 Flash 中保存当前轮文本、最终回答、命令文本、审批文本或设备问答文本，只保存配对凭据、设备 ID/名称和连接配置；
   - 页面使用有界页面缓冲：最多两页，每页最多 128 个步骤条目、160 个条目、8192 字节文本（含步骤 `detail`），每个文本条目最多 1024 字节；接收中的页面也计入两页上限。页面分配失败要安全丢弃/重试，不能覆盖仍显示的完整页面；
   - 不再保留 16 KiB 最终回答缓冲、256 行步骤缓冲或“已省略 N 步”逻辑。电脑端保留完整当前轮；超出设备内存的旧页只从设备缓存淘汰，随时可重新请求；
   - 为同时满足“滚动查看当前轮全部内容”和避免卡死，显示区采用**行/虚拟列表 + 固定数量可见行**（例如只创建 10–12 行 label，滚动时刷新窗口），不要为整页文本创建大量或单个超长 LVGL 对象；页面项释放后再复用内存；
   - 本版本没有 TLS/证书/加密，设备端不需要 mbedTLS 握手或证书存储。

8. **语音输入与设备 prompt（可选 `voice-input` 扩展）**

   - 在 `pair_result` 和 `auth_result` 的成功结果中声明 `voice-input`；只有当前已认证的活动连接才发送语音和 prompt；
   - 录音结束生成 44 字节标准 μ-law WAV 头，按 `5376` 字节分块，每块独立 Base64；每个 `voice_chunk` 只发送一次，不等 ACK；
   - 支持 300–15000 ms、至少 1 块、最多 45 块的录音；最后一块可以更短。不要在收到 `voice_result` 之前把识别文本当成已提交；
   - 只通过 `voice_result.id` 匹配当前等待的 id；忽略迟到、不匹配或已取消的结果；收到失败码时显示 `message`，不要无限自动重试；
   - 识别文本必须展示给用户并让用户确认/取消；用户确认后才发送 `prompt`，不得自动提交，也不得把识别文本用作选项问答答案；
   - 同一连接一次只等待一个 prompt 结果；`prompt.id` 必须按 `prompt-<数字>` 生成并等待匹配的 `prompt_result`，不要在结果到达前重发同 id。结果只代表 DSH 已接受输入，不代表任务已经完成；
   - 收到 `prompt_result.ok=false`（`agent_busy`/`no_session`/`approval_pending`/`test_running`/`invalid_text`/`submit_failed`/`unsupported`）时保持或恢复设备 UI，不自动切换会话；
   - 设备本地上传中取消或连接断开时，直接丢弃当前录音/上传状态；协议没有 `voice_cancel`。可以开始新的 `voice_begin`，但旧的在途识别结果仍可能到达，必须按 id 忽略。

9. **建议的验收场景**

   - 设备连接 Wi-Fi，进入 DSH 监控模式且未配对：UDP 发现返回 `paired:false,pairingOpen:true`；
   - 电脑管理页搜索到设备，点击配对：设备弹窗，同意后电脑保存 token 并收到 `welcome`/视图；拒绝后电脑显示失败且设备仍未配对；
   - 电脑端杀掉/重启 DSH 后，设备重新满足监听条件（DSH 模式 + Wi-Fi + 亮屏未锁屏）时，能被电脑自动发现并用 token `auth` 重连，不需要再弹窗；
   - 设备退出 DSH 监控模式、熄屏、锁屏或 Wi-Fi 断开：电脑连接断开、搜索不到设备，但后台继续搜索且不报永久错误；条件恢复后电脑自动恢复连接；
   - 设备屏幕熄灭时未配对：电脑搜不到设备（或设备按策略不监听），不会出现配对弹窗；已配对时电脑同样把离线当作正常搜索，亮屏解锁后自动重连；
   - HTTP/UDP 广播被屏蔽时，电脑按设备 IP 单播搜索仍能找到；
   - 电脑端“解除配对”在活动连接上成功（设备随后关闭连接），电脑删除本机 `pairings.json` 记录且不自动重连；
   - 电脑端“解除配对”在无活动连接时，通过 UDP 发现或保存的 IP/tcpPort 建立临时 TCP 连接并成功；
   - 设备已经未配对时再次远程解除，收到幂等 `ok:true` 后电脑也清理本地记录；
   - 远程解除返回 `auth_failed`、`invalid_request`、`internal`、超时、连接失败或旧固件 `unsupported_type` 时，电脑保留本机记录并显示清晰失败原因，可重试；
   - 仅删除本机记录时，界面明确警告设备仍保留旧 token，之后新配对会被 `already_paired` 拒绝，必须在设备端解除/清空 NVS；
   - 设备端解除配对后关闭当前连接，电脑发现设备 `paired:false` 并停止自动重连，提示需要重新配对；
   - `pairingOpen:false` 或设备返回 `not_pairing` 时，管理页只是不可配对/等待设备状态，不显示协议错误；
   - 设备在线时批准和拒绝各一次，桌面端不出现重复审批入口；设备断线后桌面端收到待审批请求；
   - 审批进行中按“停止本轮”，设备审批弹窗关闭，并看到最终 idle；
   - 设备长时间运行、心跳丢失、重连后不显示过期审批；
   - 大命令/大工具参数触发“留在桌面端”的回退，而不是在设备上显示截断的允许按钮；
   - 一轮任务开始后，设备请求并显示用户消息页面和初始步骤；步骤行以“运行中 思考 …”/“运行中 运行命令 …”等中文行出现；结束后变为“已完成 …”；
   - 运行命令步骤带 `description` 时显示缩进摘要行；无描述时不显示第二行；正在运行/已完成/失败/已取消四种状态都支持；
   - 进行中的步骤耗时在设备本地递增，无需电脑每秒发送更新；重连后耗时从页面/更新重新得到；
   - 超过 128 个步骤时设备请求下一页，能够向前/向后滚动查看当前轮全部步骤；设备内存中始终不超过两页；
   - 一轮正常完成后，最终回答从新页追加；即使超过 16 KiB，也能通过滚动查看完整答案，没有截断提示；
   - 用户向上滚动旧页时不会丢失内容；新页或最终回答到达时，在底部则跟随，不在底部则显示新内容提示；
   - 开始下一轮任务时，设备上的上一轮全部页面立即清空，只显示新一轮的用户消息和步骤；
   - `reset` 后旧 `binding`/`turn` 的 `page_request` 返回 `page_error`，旧页面传输不会覆盖新轮；
   - 断线重连后只保留当前轮，清空旧页缓存后重新请求当前轮页面，不重放旧轮次；
   - 声明 `voice-input` 的设备录制一段跨多块（包括最后一块较短）的语音：设备收到 `voice_result.ok=true` 和正确文本；设备未确认前不会出现新的用户消息；
   - 设备确认后发送 `prompt`：在设备端超时前收到匹配的 `prompt_result`；DSH 当前空闲根会话随后通过正常 `update` 出现该普通用户消息和步骤；插件不额外发送 `reset`/手动 `update`；
   - 运行中、审批等待中、设备测试中、无当前会话时发送 prompt，分别返回 `agent_busy`、`approval_pending`、`test_running`、`no_session`；同一 id 重发不产生第二次提交；在途断开连接后不出现迟到结果；
   - 未声明 `voice-input`、旧连接、非当前连接发送语音/ prompt 时，不能被识别、不能创建任务；当前连接未声明能力发送 prompt 时按协议返回 `unsupported`；
   - 缺失/重复/乱序块、字节数不一致或 WAV 头错误的语音在 `voice_end` 后返回 `invalid_audio`；没有 `voice_end` 的上传在约 8 秒后丢弃，不产生识别；新的 `voice_begin` 会丢弃旧上传；
   - 第一次识别时按需启动本地 sidecar，识别成功后设备收到文本；插件启动前已经存在的健康 sidecar 不被插件停止；插件自己启动的 sidecar 在插件退出时被停止；启动/识别超过 27 秒时设备收到 `asr_timeout`；sidecar 缺失或启动失败时收到 `asr_unavailable`；
   - 设备将识别文本展示给用户后，用户可以取消（不发送 prompt）或确认；取消不会改变 DSH 会话。

## 8. 开发与验证状态

- 插件 Host 半侧使用 Node.js 内置模块（`net`、`dgram`、`http`、`crypto`、`fs` 等），Client 半侧是手写的 `window.__ModuleLoader__` bundle，没有运行时依赖，没有构建步骤。
- 目录 `test/` 包含 UDP 发现、PC 侧协议客户端、本机配对记录、明文 TCP 握手、PC 桥接集成、分页传输、编辑/写入行数统计、选项问答与能力声明、语音 WAV 组装/超时清理/sidecar 生命周期与错误映射、设备 prompt 的 Host 调用与错误码、设备测试模拟会话生成、管理页、Host 入口注册、DSH 控制台 API，以及 Client 焦点上报/面板注册和 Host 焦点路由的 Node 测试。
- 当前环境使用 Node 24 逐文件执行测试，**90 个测试全部通过**；集成测试使用真实本机 UDP/TCP 的假设备覆盖：发现 → 配对 → welcome/reset → 页面请求/分帧传输 → 用户消息与中文“思考”/工具步骤/命令摘要 → 编辑/写入步骤的增删行数 → 超过 128 步骤的分页 → 完整最终回答多页 → 新一轮清空 → 重连后按需重新抓页 → 审批 → 设备选项问答 → 设备控制台测试按键的完整模拟会话/提示队列/真实间隔步骤与最终回答分页/聚焦恢复/设备停止 → 停止 → 断线委托 → 自动重连 → 活动连接远程解除/临时连接远程解除 → 幂等成功 → 失败保留 → 离线等待与恢复。测试也验证了管理页解除配对按钮 API、解除中状态、`pairingOpen:false`/`pair_result.not_pairing` 的正常处理、本机 `pairings.json` 在成功/失败路径下的变化、控制台路由的输入校验、问答能力缺失时的桌面回退、审批/问答共享队列和 `reset.question`。语音相关测试覆盖：多块/单块/短尾块/空块拼接、缺失/乱序/重复/字节不一致/无效 WAV、8 秒残留清理、新 begin 替换、断开中止、空/超长/非法 UTF-8、`asr_unavailable`/`asr_timeout`/`asr_failed` 映射、27 秒总超时；sidecar 测试使用假 `fetch`/`spawn` 覆盖惰性启动、健康实例视为外部、启动失败、HTTP 错误、超时、停止脚本、仅停止自有实例和非回环地址拒绝；prompt 测试覆盖 Host 请求形状、队列模式、能力/会话/运行中/审批/测试/文本校验、在途与已完成重复 id 的幂等、同一连接第二个 prompt 的拒绝、提交超时、Host 错误映射和断线中止。另外用一份真实 DSH 会话日志回放检查了：`agent/inbox/spliced` 提示词（同一轮两条排队用户消息之间有空行）、346 个步骤、39 条命令 `description` 摘要，以及页面生成；回放无解析/运行错误。
- 阶段一（0.5.0 / 协议 v3）已在用户真实 DSH Desktop 与设备硬件上验证过配对、连接和会话标题/步骤监控；用户随后反馈 v4（0.6.0）的步骤/最终回答在设备上运行正常且不再死机。`0.7.0` 的协议 v5 分页、用户消息、命令摘要、完整回答多页和 DSH 内控制台，`0.8.0` 的编辑/写入行数和设备选项问答，`0.9.0` 引入、`0.9.3` 调整节奏的设备控制台测试按键，以及 `0.10.0` 的语音输入、sidecar 生命周期和设备 prompt，都需要对应设备固件和实际 DSH Web 界面验证。
- **v5 的电脑侧实现尚未在真实 v5 设备上做端到端验证。** 目前页面解析、命令摘要、提示词、页面分割、分页传输、过期页请求、问答接管、能力声明和控制台路由覆盖是 Node 测试；真实环境需要重点确认：P4/U4 的 v5 协议版本和发现握手；设备启动/重连后的 `reset` + `page_request` 循环；用户消息在开头显示且多个排队消息分隔；长步骤页和长最终回答的滚动；最多两页缓存；命令摘要缩进行；页面加载时的滚动位置与“新内容”提示；新 turn 清空；审批/配对/停止/远程解除/锁屏行为未被破坏。
- 新增能力的真实环境重点：设备 `pair_result`/`auth_result` 的 `features` 被插件读到；选项问答能在设备上显示并回传，`multiSelect`/多问题/跳过/过期/无效答案路径正确；设备断线或切换会话时问答返回桌面；编辑/写入步骤的 `diff` 行数正确（包括 write 新建文件），颜色为增加绿色/删除红色；DSH 的 `user-questions/request` 接管时桌面不出现重复问答卡片，且普通问答工具结果中的标签与选项一致；审批与问答并发时仍只有一个设备提示。`0.9.3` 还要在真实控制台验证：测试按键可见且只有连接设备时可启动；测试可覆盖用户消息、步骤列表、审批、选项问答和最终回答分页；**测试步骤以真实间隔发送时设备不会因事件队列溢出而断连**；测试结束后“停止测试”能回到原会话；设备端停止按钮在测试运行中能结束测试；测试期间的真实 UI 焦点报告不会抢占设备，停止后再应用。
- `0.10.0` 的真实环境重点：设备固件已经发送 `voice-input` 能力、standard μ-law WAV 和 `prompt` 时，插件能完成上传、识别和普通会话消息提交；首次冷启动在 30 秒设备等待内成功的实际概率；本地 sidecar 的启动、`/health`/表单识别/停止路径在真实 DSH Host 权限下工作；插件启动前已存在的 sidecar 不被误停；DSH 的 `ctx.inject(['sessionController'])` 能收到服务，`sessionController.prompt` 的直接 Host 调用在当前 DSH Desktop 版本中确实创建普通 user-rpc 消息、走 `agent.followup`/next-turn、在准入后返回，并且不会因设备端 prompt 而被桌面 UI 或焦点切换重复提交；设备侧对 `voice_result`/`prompt_result` 的 id 匹配、取消/超时/错误显示和“确认后才发送 prompt”的交互正确。
- 真实 DSH 侧仍建议复测：Client bundle 由 DSH Desktop `0.2.2-rc.1` 的 `dsh.client` 加载链加载并收到 `sessions`/`layout`/`slots`/`locale`；`sidebar.panellist` + `main` 面板注册；`agent/inbox/spliced` 与 `user/message` 的提示词顺序；`session/event` 同时投递 `turn/start`、`step/start`、`step/end`、`assistant/message`；Windows 防火墙收到 UDP 发现回复；审批/问答 request 在本插件接管时桌面端不出现重复弹窗；`user-questions/request` 的 waterfall 优先级；`agent.cancel({kind:"user"}, {keepInbox:true})` 的实际行为；`sessionController.prompt` 的直接 Host 调用和 `ctx.sessionController` 服务可见性；以及 DSH 升级后的 Host 事件兼容性。
- 旧版本（0.2.x/0.3.0）的证书、配对码、设备主动连接电脑的协议和测试已经删除；旧配对文件只保留备份，不能用于 v5。`0.4.0`/`0.5.0` 的 v3 握手、unpair 和旧 item 时间线测试、`0.6.0` 的 v4 步骤/最终回答测试已被 v5 分页测试取代。
