# DSH Device Bridge 可选能力接入（0.8.0+）

插件版本：`0.8.0` 引入编辑/写入行数和设备选项问答；`0.9.0` 新增、`0.9.3` 调整节奏的电脑端控制台测试按键只使用现有 v5 消息，不要求设备端改动；`0.10.0` 新增设备语音输入和设备 prompt（`voice-input` 能力）。协议版本仍是 **v5**（`v: 5`，`dsh-device-bridge/5`）；发现、配对、页面、审批、远程解除、语音和 prompt 都使用同一套 v5 分帧。本文说明这些能力的设备接入方式。具体 UI 布局、弹窗形式、字号和样式由设备端决定；这里只描述设备需要理解的数据与交互语义。

## 1. 能力声明

设备在成功握手的 `pair_result` 或 `auth_result` 中增加可选字段：

```json
{
  "v": 5,
  "type": "auth_result",
  "ok": true,
  "features": ["user-question-options", "voice-input"]
}
```

- `features` 是字符串数组；插件识别 `"user-question-options"` 和 `"voice-input"`，未知项忽略。
- 设备应在 `pair_result` 和 `auth_result` *两者* 的成功结果中都带上自己支持的能力数组，插件每条连接都会重新读取。
- 只有声明了 `"user-question-options"` 的设备，插件才会向它发送选项问答；没有声明的设备，所有问答完全留在 DSH 桌面端。
- 只有声明了 `"voice-input"` 的设备，才会处理它发来的 `voice_begin`/`voice_chunk`/`voice_end` 和 `prompt`；未声明的语音消息被忽略，未声明的 prompt 返回 `unsupported`。语音识别在电脑本机完成，不向任何外部服务发送音频。
- 编辑/写入行数统计不需要能力声明。插件随步骤下发可选 `diff` 字段，旧设备不认识时忽略即可。
- 设备端已有旧的 v5 实现时不需要为了识别 `features` 中的未知字符串做额外处理；只需在不声明能力时不要发送语音/prompt。

协议版本和 `dsh-device-bridge/5` 字符串不变，U4 发现版本不需要改动。

## 2. 编辑/写入行数统计

文件步骤成功后，插件在步骤对象中增加一个可选字段：

```json
"diff": { "added": 2, "removed": 3 }
```

它出现在两个位置，字段相同：

- 页面条目中的步骤：`page_items.items[]`（`kind: "step"`）；
- 步骤更新：`update.ops[]` 中 `op: "upsert_step"` 的 `step`。

语义：

- 只有成功的编辑/写入类工具结果才会带 `diff`；步骤运行中没有该字段，失败结果也没有。
- `added`、`removed` 是非负整数，分别是该步骤新增和删除的行数；插件根据 DSH 的应用后 diff 元数据按行计算，写入新建文件时根据写入内容计算新增行数。
- 插件不发送文件路径、文件内容或 diff 原文。
- 展示时保持与 DSH 相同的颜色语义：增加行数 `+N` 用绿色，删除行数 `-N` 用红色。具体排版由设备端决定。

示例：

```json
{
  "kind": "step",
  "id": "tool:call_1",
  "label": "修改文件",
  "state": "done",
  "durationMs": 5000,
  "page": 0,
  "diff": { "added": 2, "removed": 3 }
}
```

## 3. 设备端选项问答

### 3.1 插件接管哪些问答

只有当前镜像会话中的请求、设备在线且已声明 `"user-question-options"`，并同时满足以下条件时，插件才接管 `user-questions/request`：

- 阻塞式请求；带 `wait.timed: true` 的前台定时问答不接管；
- 每个问题都有至少一个 `options`；
- 问题没有 DSH 的 `intent`（例如计划审批等特殊展示）。

设备端收到的只能是普通选项问答。插件不会把自由文本输入框或 `custom` 答案发给设备；需要自由文本、没有选项、特殊意图或定时等待的问答留在 DSH 桌面端。

一个问题批次可以包含多个问题，也可以包含 `multiSelect` 问题。插件会把这些问题和选项一起下发，设备端收集完整答案后一次回传。

审批（`approval/request`）和设备问答共用插件的阻塞提示队列：同一时刻设备只会有一个正在等待的**审批**或**选项问答**，不会同时出现两个。两者都使用现有协议中“打开提示/关闭提示”的模式；具体呈现方式由设备端决定。

### 3.2 电脑发给设备

#### `reset.question`

现有 `reset` 增加可选字段 `question`：

- 当前没有设备端问答时为 `null`；
- 当前有一个等待中的设备端问答时，值为下面的问答对象。

`reset` 仍然表示清空设备旧状态后按本消息重建；设备应清除旧审批、旧问题和旧缓存。因为审批和问答共用队列，`reset.approval` 与 `reset.question` 不会同时是非空对象。

#### `update` 中的两个 op

```json
{
  "v": 5,
  "type": "update",
  "seq": 12,
  "ops": [
    {
      "op": "open_question",
      "question": {
        "id": "uq_0123456789abcdef0123456789abcdef",
        "questions": [
          {
            "id": "approval_style",
            "header": "请选择",
            "question": "这次需要采用哪种方式继续？",
            "multiSelect": false,
            "options": [
              { "label": "继续", "description": "按当前计划继续执行" },
              { "label": "停止", "description": "结束当前轮次" }
            ]
          }
        ]
      }
    }
  ]
}
```

`open_question` 打开或更新一个选项问答；`close_question` 关闭指定的问答：

```json
{ "v": 5, "type": "update", "seq": 13, "ops": [ { "op": "close_question", "id": "uq_0123456789abcdef0123456789abcdef", "outcome": "answered" } ] }
```

`outcome` 为 `answered`、`cancelled` 或 `delegated`。设备只按 `id` 关闭对应弹窗；同一时刻只有一个活动问答。

问答对象字段：

```json
{
  "id": "uq_……",
  "questions": [
    {
      "id": "q1",
      "header": "可选标题",
      "question": "问题正文",
      "detail": "可选补充说明",
      "multiSelect": false,
      "options": [
        { "label": "选项文本", "description": "可选说明" }
      ]
    }
  ]
}
```

- `id` 是本次问答的稳定标识，设备回答时必须原样回传；
- 每个 `questions[].id` 也是稳定标识，回答时按它对应；
- `header`、`detail`、`options[].description` 都可省略；
- `multiSelect` 表示该问题是否允许多选；
- 插件没有自由文本答案通道，因此设备端不需要显示文本输入框；只需要展示问题和选项。

数据规模限制：最多 `8` 个问题、每个问题最多 `16` 个选项、整个问答对象序列化后最多 `6000` 字节（UTF-8）。超过限制或无法装入单个协议帧的问答会留在 DSH 桌面端，不会发送到设备。

### 3.3 设备发给电脑

```json
{
  "v": 5,
  "type": "question_answer",
  "id": "uq_0123456789abcdef0123456789abcdef",
  "answers": [
    { "id": "approval_style", "selected": ["继续"] }
  ]
}
```

- `answers` 必须为问答对象中的每个问题各包含一项，顺序不限；`id` 必须是该问题自己的 `id`。
- `selected` 是选项 `label` 组成的数组：
  - `multiSelect: false` 的问题最多选一个；
  - `multiSelect: true` 的问题可以选多个；
  - 不允许重复 label；
  - 空数组表示该问题明确跳过（与 DSH 普通问答的跳过语义一致）；
  - `label` 必须来自该问题已下发的 `options`。
- 不要发送 `custom` 字段；设备端路径不接受自由文本答案。
- 只有当前活动问答的 `id` 可以提交。电脑校验通过后会把答案作为 DSH `ask_user_question` 的结果返回，并发送 `close_question`；校验失败或过期时电脑返回 `error`。

### 3.4 电脑返回的错误

- `stale_question`：该问答 ID 不是当前活动问答（已过期、已关闭或尚未打开）。
- `invalid_question_answer`：答案批次不能通过校验；当前问答仍保持活动，可以修正后重试。
- `invalid_question`：`question_answer.id` 缺失或格式非法。

### 3.5 断开和回退

- 设备断线、切换会话或解除配对时，等待中/排队中的问答会交给 DSH 正常桌面链；成功停止当前轮次或插件卸载时按取消处理，不会自动选择选项，也不转到桌面端。
- 已交给桌面链的问答不会在设备重新连接后重新出现；设备重连后的 `reset.question` 只包含当前仍由设备持有的问答。
- 设备没有声明 `"user-question-options"` 时，插件不会向它发送问答；这类请求直接走桌面端。
- 定时问答、带 `intent` 的问答、没有选项的问答始终走桌面端。

## 4. 0.9.0+ 控制台测试按键（设备端无需改动）

插件端的设备控制台新增“测试按键”。它会临时在设备上生成一个普通 v5 会话，用来测试显示和交互，不调用真实 DSH 模型，也不消耗 token。设备端不需要新增消息类型、能力声明或界面分支。

测试会话的标题是 `设备测试（模拟一轮）`，设备会收到与真实会话相同的 `reset`、`page_*`、`update`、审批和设备问答流程，内容包含：

- 两条排队用户消息（中间有空行分隔）；
- 思考、运行命令、读取文件、修改文件、写入文件等步骤，以及成功、失败、取消状态；
- 命令 `description` 摘要和编辑/写入的 `diff` 行数；
- 一个权限审批和一个选项问答；选项问答仍只在设备已声明 `"user-question-options"` 时显示；
- 40 个额外步骤，每步间隔约 500–800ms，仍通过正常的逐步 `update` 发送；以及足够长的最终回答，用于验证页面请求、缓存和最终回答滚动。

测试期间插件的当前镜像会话临时切到该测试会话，真实设备上的焦点会延后到测试结束后恢复。点击控制台的“停止测试”、设备端在测试运行中发送停止请求，或设备断开连接，都会结束测试并恢复真实会话。

如果设备端已经有完整的 v5 页面、审批和选项问答实现，这条路径不需要任何新增代码即可使用。

测试按键最初把 140 个额外步骤压缩在约 1.4 秒内发送，实测设备会在问答提交后的步骤生成阶段因 `DSH event queue overflow; dropping connections` 断连；`0.9.1` 的更新合帧和 `0.9.2` 的“生成后分页拉取”都只是临时降低压力。`0.9.3` 改为贴近真实会话的节奏：额外步骤减少到 40 个，间隔约 500–800ms，并重新通过普通逐步 `update` 发送；长最终回答仍按正常分页流程。这样不再需要测试专用的批量抑制模式，协议、能力声明和设备端问答处理都没有变化；设备端不需要为这个修复新增代码。

## 5. 0.10.0+ 设备语音输入与 prompt（`voice-input`）

语音输入和设备 prompt 是协议 v5 的可选扩展。完整的字段、错误码和边界见 [README.md](./README.md) 5.10 节；本节给设备端 agent 的实现要点。设备侧 UI 由固件自行决定，但必须满足“识别文本先显示给用户、用户确认后才发送 `prompt`”的交互要求。

### 5.1 能力与连接限制

设备在 `pair_result` 和 `auth_result` 的成功结果中通过 `features` 加上 `"voice-input"`（可以同时保留 `"user-question-options"`）。插件只在**当前已认证的活动连接**上处理语音和 prompt：

- 未认证、旧连接、非当前连接的消息一律不处理；
- 当前连接没有 `voice-input` 时，语音上传消息被忽略；`prompt` 返回 `prompt_result.ok=false, code:"unsupported"`（id 合法时）；
- 设备不需要实现 `voice_cancel`；本地上传中取消或断线后，插件按超时或连接关闭清理残留状态。

### 5.2 上传格式

设备先发 `voice_begin`，每轮主循环最多发送一个数据帧，按 `seq` 顺序发 `voice_chunk`，最后发 `voice_end`。参考字段：

```json
{"v":5,"type":"voice_begin","id":"voice-1","format":"wav_mulaw","sampleRate":16000,"channels":1,"bits":8,"durationMs":1000,"bytes":16044,"chunks":3}
{"v":5,"type":"voice_chunk","id":"voice-1","seq":0,"data":"..."}
{"v":5,"type":"voice_end","id":"voice-1","chunks":3,"bytes":16044}
```

- `bytes` 是整个 WAV 的字节数，包含标准 44 字节 RIFF/WAVE 头；`durationMs` 只用于日志；`chunks` 为 1–45；
- WAV 必须是 `format=wav_mulaw`、16000 Hz、单声道、8-bit，数据区为 μ-law；插件校验 RIFF/`fmt `/`data` 长度和实际字节数；
- 每个 `data` 是独立、带 `=` 填充的标准 Base64，解码后最多 5376 字节（最多 7168 个字符）；最后一个 chunk 可以更短或为空（`""`）；
- 每个 `voice_chunk` 都是单向发送，不等 ACK；插件只在 `voice_end` 之后回 `voice_result`；
- 没有 `voice_end` 的上传在约 8 秒无新帧后丢弃；同一连接新的 `voice_begin` 会丢弃旧的未完成上传/在途识别；连接关闭也会丢弃；
- 序列缺失/重复/乱序、块数与提交不一致、字节数不一致、Base64 无效、WAV 头无效时，在 `voice_end` 后返回 `voice_result.ok=false, code:"invalid_audio"`。

### 5.3 识别结果

成功结果：

```json
{"v":5,"type":"voice_result","id":"voice-1","ok":true,"text":"请帮我检查一下项目的构建脚本"}
```

- `text` 已去掉首尾空白，非空、有效 UTF-8、长度不超过 1024 个 UTF-8 字节；
- 错误结果包含 `id`、`ok:false`、简短 `code` 和中文 `message`（最多 127 字节）。错误码包括 `invalid_audio`、`asr_unavailable`、`asr_timeout`、`asr_failed`、`empty_text`、`text_too_long`；设备应显示 `message`，忽略不认识的错误码；
- 设备必须按 `id` 匹配；迟到、id 不匹配或用户已经取消的结果直接忽略；
- 插件整体识别期限为 27 秒（包括按需启动本机 faster-whisper sidecar 的时间），比设备侧 30 秒等待短；超时返回 `asr_timeout`；
- 插件只访问本机回环 `127.0.0.1:9000`。sidecar 第一次识别时惰性启动，已有健康实例视为外部，不停止；插件启动的实例在插件关闭时通过现有 `stop-whisper.ps1` 停止。插件不注册服务或开机自启。

### 5.4 用户确认与设备 prompt

识别文本必须先在设备上显示给用户，由用户确认或取消；确认后才生成新的 `prompt` id 并发送：

```json
{"v":5,"type":"prompt","id":"prompt-1","text":"请帮我检查一下当前项目的构建状态"}
```

- `prompt` 只在当前已认证且声明 `voice-input` 的连接上处理；
- `text` 必须非空、有效 UTF-8、不超过 1024 个 UTF-8 字节；插件按收到的文本原样提交，不自动改动；
- 插件在提交前检查当前根 agent/session/binding、agent 空闲、当前没有本插件等待中的审批或选项问答、设备测试未运行；只有全部满足才通过 DSH Host `sessionController.prompt` 以 `mode:"queue"` 提交为普通用户消息；
- 设备侧同一时刻只等待一个 `prompt_result`；重复的已完成 id 由插件缓存结果并重放，不重复提交；重复的在途 id 不生成第二条提交；不同 id 在前一个在途时返回 `agent_busy`；
- 插件在 DSH Host 接受输入后立即回 `prompt_result.ok=true`，不等待任务完成；之后设备通过正常 `update` 看到该轮内容；插件不会额外发送 `reset`/手动 `update`；
- 8 秒内没有完成时返回 `submit_failed`（设备侧等待 10 秒）；Host 具体拒绝原因映射为 `agent_busy`、`no_session` 等；服务不可用也是 `submit_failed`；
- 设备在结果到达前断开时，插件丢弃在途状态，不向断开的连接回迟到结果；用户取消语音提交、或设备端提示失败时，不自动重发。

### 5.5 兼容性

- 语音/prompt 消息只扩展设备→电脑和电脑→设备的类型，不改变 handshake、页面、审批、心跳或 v5 版本号；
- 未声明 `voice-input` 的旧 v5 固件保持原行为；未实现的设备无需发送任何语音消息；
- 现有 sidecar 的 `logs\whisper-server.log` 会记录完整识别文本，这是 sidecar 的既有行为；插件自身只记录长度/耗时/错误码，不输出完整识别文本或 prompt 文本。请按敏感数据处理该日志。
