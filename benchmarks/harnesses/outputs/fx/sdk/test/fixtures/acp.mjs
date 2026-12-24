#!/usr/bin/env node
import assert from 'node:assert/strict';
import { createInterface } from 'node:readline';

function send(message) {
  process.stdout.write(JSON.stringify({ jsonrpc: '2.0', ...message }) + '\n');
}

const reply = (id, result) => send({ id, result });
const fail = (id, message) => send({ id, error: { code: -32000, message } });
const done = (id, stopReason = 'end_turn') => reply(id, { stopReason });
function update(sessionId, update) {
  send({ method: 'session/update', params: { sessionId, update } });
}
function text(sessionId, text) {
  update(sessionId, { sessionUpdate: 'agent_message_chunk', content: { type: 'text', text } });
}

const sessions = new Set();
const waiting = new Map();
const permissions = new Map();
let initialized = false;

for await (const line of createInterface({ input: process.stdin })) {
  const { jsonrpc, id, method, params, result } = JSON.parse(line);
  assert.equal(jsonrpc, '2.0');
  const sid = params?.sessionId;
  if (method === 'initialize') {
    assert.equal(params.protocolVersion, 1);
    assert.equal(initialized, false);
    initialized = true;
    reply(id, { protocolVersion: 1, agentCapabilities: { mcpCapabilities: { http: true } }, authMethods: [] });
  } else if (method === 'session/new') {
    assert.ok(initialized);
    assert.equal(params.cwd, process.env.EXPECTED_CWD);
    if (process.env.FAIL_NEW === 'yes') {
      fail(id, 'fixture session error');
      continue;
    }
    const sessionId = `session-${sessions.size + 1}`;
    sessions.add(sessionId);
    reply(id, { sessionId });
  } else if (method === 'session/prompt') {
    assert.ok(sessions.has(sid));
    const [block] = params.prompt;
    assert.equal(block.type, 'text');
    if (block.text === 'crash') process.exit(17);
    if (block.text === 'proxy exclusions') {
      text(sid, JSON.stringify([process.env.NO_PROXY, process.env.no_proxy]));
      done(id);
    } else if (block.text === 'error') {
      fail(id, 'fixture prompt error');
    } else if (block.text === 'wait') {
      waiting.set(sid, id);
      text(sid, 'started');
    } else if (block.text === 'permission') {
      const toolCall = { toolCallId: 't1', title: 'Write notes', kind: 'edit', rawInput: { path: 'notes' } };
      update(sid, { sessionUpdate: 'tool_call', status: 'pending', ...toolCall });
      const options = [
        { optionId: 'always', name: 'Always', kind: 'allow_always' },
        { optionId: 'allow', name: 'Allow', kind: 'allow_once' },
        { optionId: 'reject', name: 'Reject', kind: 'reject_once' },
      ];
      const requestId = `permission-${id}`;
      permissions.set(requestId, { sid, id });
      send({ id: requestId, method: 'session/request_permission', params: { sessionId: sid, toolCall: { ...toolCall, content: [] }, options } });
    } else {
      update(sid, { sessionUpdate: 'agent_thought_chunk', content: { type: 'text', text: 'private' } });
      text('unrelated-session', 'wrong stream');
      text(sid, 'echo: ');
      text(sid, block.text);
      done(id);
    }
  } else if (method === 'session/cancel') {
    assert.equal(id, undefined);
    assert.ok(waiting.has(sid));
    done(waiting.get(sid), 'cancelled');
    waiting.delete(sid);
  } else if (!method && permissions.has(id)) {
    const pending = permissions.get(id);
    permissions.delete(id);
    assert.equal(result.outcome.outcome, 'selected');
    const choice = result.outcome.optionId;
    const content = [{ type: 'content', content: { type: 'text', text: choice } }];
    update(pending.sid, { sessionUpdate: 'tool_call_update', toolCallId: 't1',
      status: choice === 'allow' ? 'completed' : 'failed', content });
    done(pending.id);
  } else if (id !== undefined) {
    fail(id, `unexpected request: ${method}`);
  }
}
