import assert from 'node:assert/strict';
import { existsSync, mkdirSync, mkdtempSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, resolve } from 'node:path';
import { test } from 'node:test';
import { fileURLToPath } from 'node:url';
import { createPikachu } from 'libpikachu';
import { provider } from './fixtures/provider.mjs';

const fixture = fileURLToPath(new URL('./fixtures/acp.mjs', import.meta.url));
const binary = process.env.PIKACHU_BIN && resolve(process.env.PIKACHU_BIN);
const native = { skip: !binary && 'Set PIKACHU_BIN to test the native ACP agent', timeout: 20_000 };
const model = 'claude-sonnet-4-6';

function setup(t, { env, ...options } = {}) {
  const home = mkdtempSync(join(tmpdir(), 'pikachu-sdk-'));
  const cwd = join(home, 'project');
  mkdirSync(cwd);
  const agent = createPikachu({
    provider: 'anthropic', model, cwd, binary: fixture,
    env: { HOME: home, EXPECTED_CWD: cwd, ...env }, ...options,
  });
  t.after(async () => {
    try { await agent.close(); }
    finally { rmSync(home, { recursive: true, force: true }); }
  });
  return { agent, cwd };
}

async function collect(session, message) {
  const events = [];
  for await (const event of session.prompt(message)) events.push(event);
  return events;
}

test('missing or blank provider and model are rejected before startup', () => {
  assert.throws(() => createPikachu({ model }), /provider/);
  assert.throws(() => createPikachu({ provider: 'openai', model: ' ' }), /model/);
});

const done = { type: 'done', stopReason: 'end_turn' };
const echo = message => [{ type: 'text_delta', delta: 'echo: ' }, { type: 'text_delta', delta: message }, done];

test('sessions route only their own text chunks and can be reused', { timeout: 5000 }, async t => {
  const { agent } = setup(t);
  const first = await agent.session();
  const second = await agent.session();
  assert.equal(first.id, 'session-1');
  assert.equal(second.id, 'session-2');
  const message = 'line one\n"café"';
  assert.deepEqual(await Promise.all([collect(first, message), collect(second, 'two')]), [echo(message), echo('two')]);
  assert.deepEqual(await collect(first, 'again'), echo('again'));
});

test('cancel reaches an active prompt before it finishes and leaves the session usable', { timeout: 5000 }, async t => {
  const session = await setup(t).agent.session();
  const events = [];
  for await (const event of session.prompt('wait')) {
    events.push(event);
    if (event.type === 'text_delta') await session.cancel();
  }
  assert.deepEqual(events, [{ type: 'text_delta', delta: 'started' }, { type: 'done', stopReason: 'cancelled' }]);
  assert.deepEqual(await collect(session, 'next'), echo('next'));
});

test('overlapping prompts reject; breaking the first stream frees the session', { timeout: 5000 }, async t => {
  const session = await setup(t).agent.session();
  for await (const event of session.prompt('wait')) {
    assert.equal(event.delta, 'started');
    await assert.rejects(collect(session, 'overlap'), /already running/i);
    break;
  }
  assert.deepEqual(await collect(session, 'next'), echo('next'));
});

test('a missing binary rejects session creation', { timeout: 5000 }, async t => {
  const { agent } = setup(t, { binary: './no-such-pikachu' });
  await assert.rejects(agent.session(), /ENOENT/);
});

for (const [name, decide, choice] of [
  ['async allow', async () => 'allow', 'allow'],
  ['explicit reject', () => 'reject', 'reject'],
  ['throwing callback', () => { throw new Error('policy failed'); }, 'reject'],
  ['missing callback', undefined, 'reject'],
]) {
  test(`permission: ${name} selects the matching one-time option`, { timeout: 5000 }, async t => {
    const requests = [];
    const session = await setup(t, {
      onPermission: decide && (request => { requests.push(request); return decide(); }),
    }).agent.session();
    const events = await collect(session, 'permission');
    const call = { toolCallId: 't1', title: 'Write notes', kind: 'edit', rawInput: { path: 'notes' } };
    if (decide) {
      assert.equal(requests.length, 1);
      assert.equal(requests[0].sessionId, session.id);
      assert.deepEqual(requests[0].toolCall, { ...call, content: [] });
    }
    assert.deepEqual(events, [
      { type: 'tool_call', ...call },
      { type: 'tool_update', toolCallId: 't1', status: choice === 'allow' ? 'completed' : 'failed',
        content: [{ type: 'content', content: { type: 'text', text: choice } }] },
      done,
    ]);
  });
}

test('only tools sessions bypass proxies for the local adapter', { timeout: 5000 }, async t => {
  const tool = { name: 'ping', description: 'Ping', inputSchema: { type: 'object' }, execute: () => 'pong' };
  for (const [tools, upper, lower, expected] of [
    [[], 'upper', 'lower', ['upper', 'lower']],
    [[tool], 'upper', 'lower', ['127.0.0.1,upper', '127.0.0.1,lower']],
    [[tool], 'internal', '', ['127.0.0.1,internal', '127.0.0.1,internal']],
    [[tool], '*', '127.0.0.1', ['*', '127.0.0.1']],
  ]) {
    const { agent } = setup(t, { tools, env: { NO_PROXY: upper, no_proxy: lower } });
    const [event] = await collect(await agent.session(), 'proxy exclusions');
    assert.deepEqual(JSON.parse(event.delta), expected);
  }
});

test('session creation reports ACP errors', { timeout: 5000 }, async t => {
  const { agent } = setup(t, { env: { FAIL_NEW: 'yes' } });
  await assert.rejects(agent.session(), /fixture session error/);
});

test('a prompt error rejects its stream without poisoning the next prompt', { timeout: 5000 }, async t => {
  const session = await setup(t).agent.session();
  await assert.rejects(collect(session, 'error'), /fixture prompt error/);
  assert.deepEqual(await collect(session, 'retry'), echo('retry'));
});

test('an unexpected subprocess exit rejects the pending stream', { timeout: 5000 }, async t => {
  const session = await setup(t).agent.session();
  await assert.rejects(collect(session, 'crash'), /exit|closed|17/i);
});

test('close settles a pending stream, is idempotent and prevents new sessions', { timeout: 5000 }, async t => {
  const { agent } = setup(t);
  const session = await agent.session();
  const stream = session.prompt('wait')[Symbol.asyncIterator]();
  assert.equal((await stream.next()).value.delta, 'started');
  const pending = assert.rejects(stream.next(), /close|exit/i);
  await agent.close();
  await pending;
  await agent.close();
  await assert.rejects(async () => agent.session(), /close|exit/i);
});

test('native: sends the model and prompt to the loopback provider and streams its answer', native, async t => {
  const { requests, env } = await provider(t, ['local answer']);
  const session = await setup(t, { binary, env }).agent.session();
  const events = await collect(session, 'local question');
  assert.deepEqual(events, [{ type: 'text_delta', delta: 'local answer' }, done]);
  assert.equal(requests.length, 1);
  assert.equal(requests[0].model, model);
  assert.ok(requests[0].messages.at(-1).content.some(block => block.text === 'local question'));
});

test('native: without a permission handler a write is denied', native, async t => {
  const { env } = await provider(t, [{ name: 'write_file', input: { path: 'notes', content: 'denied' } }, 'finished']);
  const { agent, cwd } = setup(t, { binary, env });
  const events = await collect(await agent.session(), 'write notes');
  const call = events.find(event => event.type === 'tool_call');
  assert.equal(call.kind, 'edit');
  assert.ok(events.some(event => event.type === 'tool_update' && event.toolCallId === call.toolCallId && event.status === 'failed'));
  assert.equal(existsSync(join(cwd, 'notes')), false);
  assert.deepEqual(events.at(-1), done);
});

for (const fails of [false, true]) {
  test(`native: an approved JavaScript tool returns ${fails ? 'an error' : 'its result'} to the provider`, native, async t => {
    const input = { who: 'Ada' };
    const { env, requests } = await provider(t, [
      { name: 'mcp', input: { action: 'call', tool: 'mcp__app__greet', input } }, 'finished',
    ]);
    const calls = [];
    const permissions = [];
    const { agent } = setup(t, {
      binary, env,
      onPermission(request) { permissions.push(request); return 'allow'; },
      tools: [{
        name: 'greet', description: 'Greet a visitor',
        inputSchema: { type: 'object', properties: { who: { type: 'string' } }, required: ['who'] },
        async execute(args) {
          calls.push(args);
          if (fails) throw new Error('visitor not found');
          return `Welcome, ${args.who}`;
        },
      }],
    });
    const session = await agent.session();
    const events = await collect(session, 'greet the visitor');
    assert.deepEqual(calls, [input]);
    assert.equal(permissions.length, 1);
    assert.equal(permissions[0].sessionId, session.id);
    const id = permissions[0].toolCall.toolCallId;
    const call = events.find(event => event.type === 'tool_call' && event.toolCallId === id);
    assert.deepEqual(call.rawInput, input);
    assert.ok(events.some(event => event.type === 'tool_update' && event.toolCallId === id &&
      event.status === (fails ? 'failed' : 'completed')));
    assert.equal(requests.length, 2);
    const result = requests[1].messages.at(-1).content.find(block => block.type === 'tool_result');
    assert.equal(result.tool_use_id, 'call1');
    assert.match(JSON.stringify(result.content), fails ? /visitor not found/ : /Welcome, Ada/);
    assert.deepEqual(events.slice(-2), [{ type: 'text_delta', delta: 'finished' }, done]);
  });
}
