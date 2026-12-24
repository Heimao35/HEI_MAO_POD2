import test from 'node:test';
import assert from 'node:assert/strict';
import { THINK_LABEL, toolStepLabel } from '../lib/step-labels.js';

test('tool steps use concise Chinese display labels', () => {
  assert.equal(THINK_LABEL, '思考');
  assert.equal(toolStepLabel('pwsh'), '运行命令');
  assert.equal(toolStepLabel('read'), '读取文件');
  assert.equal(toolStepLabel('edit'), '修改文件');
  assert.equal(toolStepLabel('write'), '写入文件');
  assert.equal(toolStepLabel('grep'), '搜索内容');
  assert.equal(toolStepLabel('glob'), '查找文件');
  assert.equal(toolStepLabel('web_fetch'), '读取网页');
  assert.equal(toolStepLabel('todo_write'), '更新计划');
  assert.equal(toolStepLabel('present'), '展示结果');
});

test('unknown tools fall back to a Chinese label and never expose the raw name', () => {
  assert.equal(toolStepLabel('some-new-tool'), '调用工具');
  assert.equal(toolStepLabel(''), '调用工具');
  assert.equal(toolStepLabel(null), '调用工具');
  assert.equal(toolStepLabel('PWSH'), '运行命令');
});
