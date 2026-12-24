/**
 * Chinese display names for DSH tool steps.
 *
 * The device must not receive raw command text or tool arguments as part of
 * the step transcript. It receives this short, human-readable label plus the
 * step state and timing. The only command-text exception is the bounded,
 * single-line `description` summary built in timeline.js for command steps.
 * Tool names are stable identifiers; labels are a presentation concern and stay
 * on the PC side so the device does not need a tool registry.
 */

export const THINK_LABEL = '思考';
export const UNKNOWN_TOOL_LABEL = '调用工具';
export const COMMAND_LABEL = '运行命令';

const TOOL_LABELS = Object.freeze({
  pwsh: COMMAND_LABEL,
  powershell: COMMAND_LABEL,
  shell: COMMAND_LABEL,
  bash: COMMAND_LABEL,
  command: COMMAND_LABEL,
  read: '读取文件',
  read_file: '读取文件',
  write: '写入文件',
  write_file: '写入文件',
  edit: '修改文件',
  edit_file: '修改文件',
  apply_patch: '修改文件',
  glob: '查找文件',
  grep: '搜索内容',
  web_search: '搜索网页',
  web_fetch: '读取网页',
  search: '搜索网页',
  fetch: '读取网页',
  read_image: '查看图片',
  todo_write: '更新计划',
  present: '展示结果',
  ask_user_question: '询问用户',
  skill: '加载技能',
  workflow: '运行工作流',
  subagent: '运行子代理',
  subagent_fork: '运行子代理',
  list_agents: '查看子代理',
  list_subagent_models: '查看模型',
  send_message: '发送消息',
  interrupt_agent: '中断子代理',
  create_goal: '创建目标',
  update_goal: '更新目标',
  get_goal: '查看目标',
  job_list: '查看任务',
  job_output: '读取任务输出',
  job_kill: '终止任务',
  schedule_create: '创建定时任务',
  schedule_edit: '修改定时任务',
  schedule_list: '查看定时任务',
  schedule_view: '查看定时任务',
  working_directory: '切换目录',
  load_workspace_dependencies: '加载依赖',
  plugin_manager: '管理插件',
});

/** Return the device-facing Chinese label for one DSH tool call. */
export function toolStepLabel(toolName) {
  if (typeof toolName !== 'string') return UNKNOWN_TOOL_LABEL;
  const key = toolName.trim().toLowerCase();
  if (!key) return UNKNOWN_TOOL_LABEL;
  return TOOL_LABELS[key] ?? UNKNOWN_TOOL_LABEL;
}

/** Known labels are intentionally exposed for tests and future device parity. */
export function knownToolLabels() {
  return Object.keys(TOOL_LABELS);
}
