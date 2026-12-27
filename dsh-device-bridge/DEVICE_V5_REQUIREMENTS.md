# DSH Device Bridge v5 设备侧修改需求

本文是插件 `0.7.0` 引入、协议 **v5** 对应的设备固件基线需求。完整线协议以 [README.md](./README.md) 第 5 节为准；本文补充设备端数据模型、页面缓存/滚动、显示样式、校验、资源约束和验收场景。`0.8.0` 仍使用协议 v5，并在此基线上增加两项可选能力（编辑/写入行数 `step.diff`、设备选项问答）；`0.10.0` 又增加可选的设备语音输入和 prompt（`voice-input` 能力，使用本机 faster-whisper sidecar）；接入方式见 [DEVICE_V5_OPTIONAL_FEATURES.md](./DEVICE_V5_OPTIONAL_FEATURES.md)。`0.9.0` 在电脑端设备控制台增加测试按键，`0.9.1`/`0.9.2` 曾调整测试流量，`0.9.3` 改为更少、更慢的真实节奏步骤；它们都只使用现有 v5 消息，不要求设备端改动。当前工作区中的设备代码没有被本插件侧修改，下列内容需要在 P4/U4 固件侧实现；语音/prompt 的具体设备侧消息、状态机和验收点以可选能力文档和产品固件实现为准。

## 1. 版本与目标

- 插件：v5 基线由 `dsh-device-bridge` `0.7.0` 引入，`0.8.0`/`0.9.0`/`0.9.1`/`0.9.2`/`0.9.3`/`0.10.0` 继续使用该协议；编辑/写入行数、设备选项问答和 `0.10.0` 的 `voice-input` 语音输入/prompt 按 [DEVICE_V5_OPTIONAL_FEATURES.md](./DEVICE_V5_OPTIONAL_FEATURES.md) 接入，`0.9.0` 引入、`0.9.3` 调整节奏的测试按键无需设备改动。
- 设备 JSON 协议：`v: 5`；发现和 welcome 的协议字符串为 `dsh-device-bridge/5`。
- 保持 4 字节大端长度前缀 + UTF-8 JSON 对象的分帧方式，单帧载荷上限仍为 `8192` 字节。
- 配对、token、认证、远程解除配对、审批、停止本轮、心跳和电源/监听条件保持不变，只把消息版本改为 5。
- 目标行为：
  - 设备仍只显示**当前聚焦会话的最新一轮**，仍然只有一个滚动区，不增加“步骤页/答案页”或弹窗；
  - 本轮直接用户消息显示在开头；
  - 所有思考/工具步骤完整保留，不再有 256 行上限；
  - 运行命令步骤的 `description` 另起一行缩进显示；
  - 完整最终回答追加在本轮末尾，不再截断到 16 KiB；
  - 设备最多只缓存两页当前轮内容，滚动到边界时向电脑请求相邻页。

## 2. 必须先改的版本点

在当前设备代码中，版本字符串和 v4 协议假设分散在 P4 与 U4 两侧，至少检查这些位置：

- `main/dsh_monitor.c`：
  - `DSH_PROTOCOL_VERSION` 从 `4` 改为 `5`；
  - `DSH_PROTOCOL_ID` 从 `"dsh-device-bridge/4"` 改为 `"dsh-device-bridge/5"`；
  - 所有 `v` 字段发送/校验改为 5；
  - 当前检查协议版本并提示 `"protocol version must be 4"` 的地方改为 5；
  - welcome 协议字符串校验改为 `/5`；
  - 删除或停止使用 v4 的 `final_answer_begin` / `final_answer_chunk` / `final_answer_end` 处理；v5 不再发送这些消息。
- `u4_a2dp/main/u4_dsh.c`：
  - UDP `discover` 校验的 `v` 从 4 改为 5；
  - 校验的 `protocol` 从 `"dsh-device-bridge/4"` 改为 `"dsh-device-bridge/5"`；
  - 回复 `announce` 的 `v` 和 `protocol` 同步改为 5；
  - 不要在 P4 改了 v5、U4 仍回答 `/4`，否则电脑根本发现不了设备。
- 设备侧发布用的 `version.txt` / `u4_a2dp/version.txt` 按设备侧发布流程更新。
- 如果设备端还有其他地方生成/比较 `dsh-device-bridge/4`、`"v": 4`、`v != 4` 或 `DSH_PROTOCOL_VERSION`（例如 UI 或辅助脚本），一并改为 5。建议先全局搜索 `dsh-device-bridge/4`、`final_answer_`、`omittedSteps`、`set_omitted_steps`、`remove_step`、`DSH_PROTOCOL_VERSION`。

P4 的 v4 JSON 解析器、状态模型和 UI 都要改成分页模型；U4 主要是发现/协议版本和转发路径。

## 3. 电脑发给设备的消息

### 3.1 `reset`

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
  "serverTime": 1798125964197
}
```

- 收到后立即清空：当前轮所有页面、正在接收的页面、旧步骤/回答状态、旧审批和旧会话状态。
- 记录 `turn`、`binding`、`pageCount`、`latestPage`、`session`、`runState`、`approval`。
- `pageCount == 0` 时 `latestPage` 必须为 `null`；`pageCount > 0` 时 `latestPage == pageCount - 1`。
- `reset` 不携带页面内容。设备清空缓存后，若 `pageCount > 0`，主动发送 `page_request` 请求 `latestPage` 和滚动需要的相邻页。
- 旧 `turn` 或旧 `binding` 的页面请求/页面传输一律丢弃。
- v4 的 `omittedSteps` 不再存在；设备模型里的 `omitted_steps`、步骤上限和“已省略 N 步”显示逻辑应删除。

### 3.2 `view_meta`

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

- 先校验 `binding`/`turn` 是否等于当前视图；旧轮/旧绑定直接丢弃。
- 更新 `pageCount`、`latestPage`。
- `changedPages` 中的页面如果已缓存，必须作废；正在显示该页时按策略重新请求。
- 新页面通常由“步骤页装满 128 项”或“最终回答从新页开始”产生；此时 `changedPages` 是新页号。最终回答可能一次产生多页。
- 如果用户当前正在跟随最新页面，且新页是最新页（或当前页已作废），请求最新页；如果用户正在滚动旧历史，不要强行跳回最新页，只在滚动区内显示“有新内容”提示，等用户回到底部时再请求最新页。
- 状态计时仍在设备本地；`view_meta` 不用于更新步骤行状态。

### 3.3 `page_request`（设备发给电脑）

```json
{
  "v": 5,
  "type": "page_request",
  "binding": "最近一次 reset 的 binding",
  "turn": 12,
  "page": 1
}
```

- `page` 为 0 起始的页面索引。
- 请求必须使用最近一次 `reset` 的 `binding`/`turn`。
- 建议同一时刻只保留一个正在传输的页面请求；等 `page_end` 或 `page_error` 后再发下一个。
- 电脑不会主动推送页面内容。`reset` 后只有元数据；设备必须自己请求页面。

### 3.4 页面响应：`page_begin` → `page_items` → `page_end`

电脑生成页面时每页最多 `128` 个步骤、`160` 个条目、`8192` 字节文本，每个文本条目最多 `1024` 字节；用户消息、步骤和最终回答都可以跨页，最终回答总是从新页开始。设备无需重新切页，但需要按这些上限校验页面尺寸；一页可能超过 8192 字节，因此内容会拆成多个帧：

```json
{ "v": 5, "type": "page_begin", "binding": "...", "turn": 12, "page": 1, "pageCount": 3, "latestPage": 2 }
```

```json
{
  "v": 5,
  "type": "page_items",
  "binding": "...",
  "turn": 12,
  "page": 1,
  "items": [
    { "kind": "text", "role": "answer", "text": "第一段……" }
  ]
}
```

```json
{ "v": 5, "type": "page_end", "binding": "...", "turn": 12, "page": 1 }
```

- 一个页面由一个 `page_begin`、一个或多个 `page_items`、一个 `page_end` 组成；`items` 按到达顺序累加。
- 设备必须缓冲正在接收的页面，只有收到匹配的 `page_end` 后才原子地替换缓存中的对应页面；未收完整的页面不能显示，也不能和新旧页面内容混用。
- 校验 `binding`、`turn`、`page` 与请求一致；若在传输过程中收到 `reset`、轮次/绑定变化或 `page_error`，丢弃该传输。
- `page_begin`/`page_items`/`page_end` 的数据在 PC 侧是同步发出的，正常情况下连续到达；设备仍应能容忍中间插入的 `update`/`view_meta`，不要把这些帧当成页面条目。
- 如果页面号不在当前 `pageCount` 内，或 `binding`/`turn` 过期，电脑回复：

```json
{ "v": 5, "type": "page_error", "binding": "...", "turn": 12, "page": 99, "code": "invalid_page" }
```

  `code` 可能为 `invalid_page`、`stale_view`、`no_session`、`invalid_request` 或 `send_failed`。设备丢弃对应请求（包括已经收到的半页），必要时根据当前元数据重新请求；不能把错误页内容显示出来。

### 3.5 页面条目

页面 `items` 有两种：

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

文本条目：

- `role` 只有 `user` 和 `answer`。
- `user` 是直接用户消息文本，位于本轮最前面；多个排队消息之间已有一个空行。
- `answer` 是最终回答，位于本轮末尾，并且从新页开始。
- 每个文本条目 `text` 不超过 1024 字节；一条用户消息或最终回答可由多个文本条目、跨多页组成。设备应按顺序连续拼接；不要把相邻文本条目当作独立段落而额外插入空行。
- 不要把 time-context、system 注入或中间 assistant 文本显示出来；插件不会发送它们。

步骤条目：

- `id`：不透明字符串（最多 96 字节），只用于同页内更新；
- `label`：中文步骤名（最多 48 字节）；
- `state`：`running`/`done`/`failed`/`cancelled`；
- `durationMs`：非负整数，运行中为计时种子，最终更新为最终耗时；
- `page`：所属页面；
- `detail`：可选，仅“运行命令”类步骤且工具调用提供 `description` 时存在，单行、最多 200 字节。

### 3.6 `update`

```json
{
  "v": 5,
  "type": "update",
  "seq": 2,
  "ops": [
    {
      "op": "upsert_step",
      "step": {
        "id": "tool:call_xyz",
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

- `upsert_step`：按 `step.id` 在缓存中查找。找到所在页（缓存中）时更新该条目；找不到时，如果 `step.page` 的页面已缓存，则追加到该页步骤顺序末尾；`step.page` 不在缓存时忽略。以后请求该页时会得到当前完整内容。
- `step.page` 是必需字段；请按页号处理，不要把新步骤一律追加到“全局步骤列表”。
- 支持 `set_title`、`set_run_state`、`open_approval`、`close_approval`，语义沿用 v4。
- `remove_step`、`set_omitted_steps` 不再发送；收到时忽略。
- 不认识的 op 忽略。
- `final_answer_begin`/`final_answer_chunk`/`final_answer_end` 不再发送；v4 的最终回答缓冲逻辑删除，最终回答只通过页面出现。

## 4. 设备端数据模型

建议的最小状态：

```text
current view:
  title, runState, binding, turn, approval
  pageCount, latestPage
  pageCache[2]   // 最多两个完整页面，另加一个正在接收的传输计时/计数
  followingLatest: bool
  newestIndicator: bool

page:
  pageIndex
  items[]:
    text: role, text
    step: id, label, state, durationMs, detail(optional), page
```

- 页面顺序以页面索引为准；页内条目顺序就是接收顺序。
- 步骤的当前状态可以独立于页面保存在内存中，但显示时只更新已缓存页面，或按需重新请求页面。
- `pageCount`/`latestPage` 由 `reset`/`view_meta` 驱动；请求页面时必须使用当前 `binding`/`turn`。
- 页面内容不需要保存到 Flash；本轮结束后随 `reset` 丢弃。

## 5. 页面缓存和滚动算法

### 5.1 两页硬限制

设备最多保留两个完整的当前轮页面。正在接收的页面也占用页面内存预算；不要出现“两个完整页 + 一个正在接收的第三页”长期并存。

请求新页前，先决定要替换哪一页（优先替换离当前阅读位置更远、不会被当前滚动视图立即需要的页面）。如果当前缓存已满，应先释放旧页，再开始请求；如果页面分配失败，保留当前可显示页面，丢弃新页并稍后重试。

### 5.2 `reset` 后

1. 清空页面缓存、当前页位置、`followingLatest` 和正在接收的页面。
2. 设置 `pageCount`/`latestPage`。
3. 如果 `pageCount > 0`，请求 `latestPage`；同时在滚动方向需要时预取相邻页。
4. 页面未到达前，在原滚动区内显示加载占位（不能增加独立页面/弹出框）。
5. 新轮开始时界面自动回到新轮顶部/最新内容，不能继续显示旧轮页面。

### 5.3 向上/向下滚动

- 当用户滚到当前加载内容的上边界，并且 `当前页 - 1 >= 0` 时，请求上一页；下边界且 `当前页 + 1 < pageCount` 时，请求下一页。
- 页面内容到达后，将新页接在已加载页面顺序中；不要出现页面索引跳变、重复条目或页面内容重叠。
- 如果在用户滚动过程中页面边界被替换，尽量保持当前阅读锚点，不要跳到无关注释页。
- 当前页与相邻页之间应连续滚动；允许在页面边界内显示加载提示，但不允许跳到另一个独立屏幕或改用“翻页按钮”代替滚动。
- 用户滚到本轮最后（最新页底部）时，`followingLatest = true`；用户向上离开底部后，`followingLatest = false`。

### 5.4 `view_meta` 到达时

- 把 `changedPages` 中已在缓存的页面标记为不可见/作废；当前显示的页一旦被作废，重新请求该页（或当前最新页，取决于当前滚动位置）。
- 若当前正在跟随最新页（在底部）：
  - `latestPage` 变化或当前最新页被作废时，请求最新页；
  - 最终回答新增多页时，请求最新页（允许用户随后向上滚动查看前面回答页）；如果 UI 设计希望从最终回答第一页开始显示，可以在跟上新页后把阅读位置回退到本轮最终回答的第一页，但必须保持“只有两页缓存”和正常滚动。
- 若用户正在阅读旧历史（不在底部）：
  - 不强制跳到最新页；
  - 在滚动区内显示“有新内容”提示；
  - 继续只按用户的滚动方向请求相邻历史页面。
- 当 `followingLatest` 重新变为 `true` 时，请求当前最新页并清除“有新内容”提示。

### 5.5 步骤更新与页面内容

- `upsert_step` 到达时只处理已缓存页面：找到 `step.id` 时更新状态/计时/摘要；找不到时按 `step.page` 在缓存页末尾追加（如果该页已缓存）。页未缓存时忽略。
- 步骤 `page` 字段不允许设备自行猜测到其他页。
- `running` 步骤耗时用设备本地单调时钟从 `durationMs` 种子继续递增；最终更新到达时冻结。不要每秒向电脑请求更新。
- 页面请求返回的是当前快照；如果请求发出后该页又发生变化，电脑会通过 `update`/`view_meta` 继续同步。设备应在页面接收完成后继续按顺序应用这些更新。

### 5.6 过期/重连/新轮

- 每次 `reset` 清空缓存；旧 `page_request` 的响应、旧页传输、旧 `update` 不得写入新轮。
- 断线重连后的首个 `reset` 不包含页面内容；设备清空缓存并重新请求当前 `latestPage`，旧轮次不能重放。
- 新一轮 `turn/start` 必须自动跳到新轮，即使用户正在浏览上一轮的旧页面。

## 6. 显示和交互

### 6.1 总体

- 仍然只有一个可上下滚动的文本区；不新增“步骤页/答案页/最终回答页”等独立页面或弹窗。
- 本轮用户消息在开头、步骤在中段、最终回答在末尾；页面只是内部传输/缓存单位，不要让用户感觉必须手动翻页。
- 删除旧的固定“最多 256 步/16 KiB 最终回答”缓冲展示；步骤可无限长（通过页滚动），最终回答可无限长（通过页滚动）。
- 不显示完整命令正文、工具参数、工具结果或推理正文；只显示中文步骤名、摘要、状态和耗时。

### 6.2 用户消息和最终回答

- `role:"user"` 文本要作为一个可换行的文本块显示在本轮最前面，不能只显示在标题/状态栏或独立页面；设备可以加“用户”小标题或采用不同的用户消息样式。
- `role:"answer"` 文本显示在本轮末尾，设备可以加“最终回答”小标题或沿用现有最终回答样式；完整显示，不截断。
- 多个用户消息之间由插件在文本中写入空行，设备无需额外处理消息边界。
- 文本条目是同一段文本的连续片段；相邻同角色片段之间不要自动加空行；页面边界也不应造成文本缺失。

### 6.3 命令摘要行

运行命令步骤显示成两行（仅当有 `detail`）：

```text
运行中 运行命令 1.0s：
            Get exact slot registration examples for global panel
```

- 第一行仍为“状态 步骤名 耗时”，末尾加冒号；第二行只显示 `detail`，缩进约 2 个汉字宽度或 12px，可用次要颜色/较小字号；
- 适用于 running/done/failed/cancelled 四种状态；摘要是 `description` 的简短文本，不是完整命令；
- 没有 `detail` 时不显示冒号和第二行；
- 本地计时只更新第一行的耗时；摘要行不需要计时；
- 摘要行是步骤显示的一部分，不能变成可点击的详情页或额外弹窗。

### 6.4 步骤状态/耗时

- 中文映射：`running`→运行中、`done`→已完成、`failed`→失败、`cancelled`→已取消。
- 每秒以内格式沿用现有 UI；本地单调时钟刷新，不向电脑每秒请求数据。
- 旧 UI 的“已省略 N 个较早步骤”删除；旧最终回答单独缓冲/页面删除。

## 7. 校验和错误

- 所有电脑帧继续校验 `v == 5`；不是 5 返回 `unsupported_protocol` 并关闭连接。
- `reset` 的 `pageCount` 必须是非负整数；`pageCount == 0` 时 `latestPage` 必须为 `null`，否则 `latestPage == pageCount - 1`。字段缺失或类型错误按协议错误处理，但不要崩溃。
- `view_meta`、`page_begin`、`page_items`、`page_end` 的 `binding`/`turn` 必须匹配当前视图；不匹配则丢弃页面数据。
- `page_request` 的 `page` 必须是当前范围内整数；旧 `turn`/`binding` 的请求收到 `page_error` 后丢弃。
- 认证前收到页面请求/显示/审批/停止消息，按 v4 的同类处理返回 `auth_required` 并关闭连接。
- 一帧 `page_items` 中的 `items` 数组应做数量/大小边界检查；页面数据不要溢出固定缓冲。单帧仍不超过 8192 字节。
- 页面分配失败时丢弃该页并允许稍后重试；不得覆盖当前正在显示的完整页面，也不得把部分页面标成完整。
- 收到 v4 的 `final_answer_*`、`remove_step`、`set_omitted_steps` 等旧消息时，忽略或按未知类型处理，不能因为兼容旧消息而破坏 v5 页面模型。

## 8. 资源、性能与回归约束

- 页面缓存最多两页；每页最多 128 个步骤条目、160 个条目（步骤+文本片段）、8192 字节文本（含 `detail`），每个文本条目最多 1024 字节。不要为整页或整轮创建单个超长 LVGL 对象；沿用/扩展当前“固定可见行 + 虚拟行缓冲”的做法。
- 页面释放、淘汰、重新请求时不要内存泄漏；分配失败要安全降级。
- 继续使用 PSRAM 存储页面/文本；不要因为分页而把整轮内容写入 Flash，也不要修改 SD、音频、电源等其他子系统的行为。
- 需要保留现有 UI 的布局/手势/动画风格，只把 DSH 监控页的转录内容改为 v5 页面显示。中文步骤名、摘要行和页面边界都需要详细注释，和项目现有 UI 注释风格一致。
- 设备端继续只允许一个已认证电脑连接；页面请求在同一连接内串行。
- 不要在普通页面、熄屏/锁屏、Wi-Fi 未连接或退出 DSH 监控模式时监听；屏幕/网络恢复后电脑仍用 token 重连，流程不变。

## 9. 建议验收场景

1. 用 v5 固件启动 P4/U4，电脑搜索能发现 `v:5`、`protocol:"dsh-device-bridge/5"` 的设备；旧 v4 固件被电脑判为不兼容。
2. 首次配对成功，电脑发送 `welcome`、`reset`（无页面内容）；设备发送 `page_request`，收到 `page_begin`/`page_items`/`page_end` 后显示当前页。
3. 新一轮任务开始时，用户消息出现在最开头（多个排队消息之间有空行），步骤行以“运行中 思考 …”出现；没有用户消息的自动轮次不插入假消息。
4. 运行命令步骤带 `description` 时，第一行末尾为冒号，第二行缩进显示摘要；状态变化后摘要仍保留；无 `description` 时没有冒号和第二行。
5. 单页步骤达到 128 项后，电脑产生新步骤页；设备收到 `view_meta` 并能请求/显示新页；继续滚动可以查看全部 200+ 个步骤，设备缓存不超过两页。
6. 最终回答超过 16 KiB：`view_meta` 显示新增页面，设备可以逐页滚动查看完整内容，没有截断提示或新弹窗。
7. 用户滚动到旧页时显示“有新内容”；回到最新页后重新请求最新页；新一轮 `reset` 立即清空旧内容并跳到新轮。
8. 拔网/退出 DSH 模式/锁屏再恢复：电脑重新 `auth`，设备清空旧页缓存并只请求当前轮页面，不显示旧轮内容。
9. 向电脑发送使用旧 `binding`/旧 `turn` 的 `page_request`，电脑返回 `page_error`；该错误页不会覆盖当前显示。
10. 审批/停止/解除配对/自动重连/心跳/电源与锁屏行为回归通过；旧“最多 256 步/16 KiB/已省略步骤”行为不再出现。
11. 真实长会话中反复滚动、切换多轮和断线重连后，设备无 LVGL 对象耗尽、PSRAM 耗尽、卡死或崩溃。

---

**现有设备侧代码的重点检查清单**

- `main/dsh_monitor.c`：版本常量、JSON 校验、reset 状态模型、update op 处理、最终回答处理器（`handle_final_answer_*`、`s_answer_buf` 等）、步骤上限/省略计数（`omitted_steps`）、网络发送的 `v`/protocol、welcome 校验；增加页面状态、`page_request` 发送、`view_meta`/`page_begin`/`page_items`/`page_end`/`page_error` 解析。
- `main/ui/ui_dsh_monitor.c` / `.h`：当前步骤列表与最终回答缓冲渲染改为页面/虚拟滚动渲染；移除 `s_omitted_steps` 和旧 `ui_dsh_monitor_set_final_answer` 固定答案缓冲入口（或改成提供页面条目的新入口）；增加用户消息/最终回答 role 显示、步骤 `detail` 摘要行和“有新内容”提示。
- `u4_a2dp/main/u4_dsh.c`：UDP 发现 `v` 和 `protocol` 的 `/4` → `/5`。
- 设备发布 `version.txt` / `u4_a2dp/version.txt`。
- 任何其他生成/校验 `dsh-device-bridge/4`、`"v": 4`、`final_answer_*`、`omitted_steps`、`remove_step`、`set_omitted_steps` 的代码或脚本。
