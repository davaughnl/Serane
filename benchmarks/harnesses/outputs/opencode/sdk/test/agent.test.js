import test from 'node:test'
import assert from 'node:assert/strict'
import { readFile } from 'node:fs/promises'
import { join } from 'node:path'
import { createPikachuAgent } from 'libpikachu'
import { fixture } from '../examples/local-provider.js'

async function setup(t, reply, config) {
  const local = await fixture(reply)
  const agent = createPikachuAgent({ ...local.options, ...config })
  t.after(async () => {
    await agent.close()
    await local.close()
  })
  return { agent, ...local }
}

async function collect(session, text = 'hello') {
  const events = []
  for await (const event of session.prompt(text)) events.push(event)
  return events
}

test('parallel sessions retain independent history; close is idempotent', async t => {
  const { agent, requests } = await setup(t, () => 'hello ⚡\nworld')
  const [a, b] = await Promise.all([agent.session(), agent.session()])
  assert.notEqual(a.id, b.id)
  const [events] = await Promise.all([collect(a, 'apple123'), collect(b, 'pear456')])
  assert.equal(events.filter(e => e.type === 'text_delta').map(e => e.delta).join(''), 'hello ⚡\nworld')
  assert.equal(events.at(-1).stopReason, 'end_turn')
  assert.equal(requests[0].model, 'demo')
  await a.close()
  await collect(b, 'again')
  const history = JSON.stringify(requests.at(-1).messages)
  assert.match(history, /pear456/)
  assert.doesNotMatch(history, /apple123/)
  await Promise.all([agent.close(), agent.close()])
  await assert.rejects(agent.session(), /closed/)
  await assert.rejects(collect(b), /closed/)
})

for (const decision of ['allow', 'reject', 'throw', 'missing']) {
  test(`write permission: ${decision}`, async t => {
    let request
    const { agent, options } = await setup(t, list => list.length === 1
      ? { name: 'write_file', input: { path: 'sample.txt', content: 'example' } } : 'done', {
      onPermission: decision === 'missing' ? undefined : async params => {
        request = params
        if (decision === 'throw') throw new Error('policy unavailable')
        return decision
      }
    })
    const session = await agent.session()
    const events = await collect(session)
    const start = events.find(e => e.type === 'tool_call')
    assert.equal(start.kind, 'edit')
    if (decision !== 'missing') {
      assert.equal(request.sessionId, session.id)
      assert.equal(request.toolCall.toolCallId, start.toolCallId)
      assert.equal(request.toolCall.content[0].newText, 'example')
    }
    const file = readFile(join(options.cwd, 'sample.txt'), 'utf8')
    if (decision === 'allow') {
      assert.equal(await file, 'example')
      assert.ok(events.some(e => e.type === 'tool_call_update' && e.status === 'completed'))
    } else await assert.rejects(file, { code: 'ENOENT' })
  })
}

test('MCP tool callback returns data to the model', async t => {
  const { agent, requests } = await setup(t, list => list.length === 1
    ? { name: 'mcp', input: { action: 'call', tool: 'mcp__app__lookup', input: { key: 'abc' } } } : 'done', {
    onPermission: () => 'allow',
    tools: { lookup: { description: 'Lookup', inputSchema: { type: 'object' },
      execute: async ({ key }) => `found:${key}` } }
  })
  const events = await collect(await agent.session())
  assert.ok(events.some(e => e.title === 'app: lookup'))
  assert.match(JSON.stringify(requests[1].messages), /found:abc/)
})

test('a pending approval can be cancelled, concurrent prompts fail', { timeout: 10000 }, async t => {
  const { agent } = await setup(t, () => ({ name: 'write_file', input: { path: 'x', content: 'y' } }),
    { onPermission: () => new Promise(() => {}) })
  const session = await agent.session()
  const events = session.prompt('write')
  for await (const event of events) {
    if (event.type === 'tool_call') {
      await assert.rejects(collect(session), /already running/)
      session.cancel()
    }
    if (event.type === 'done') assert.equal(event.stopReason, 'cancelled')
  }
})

test('missing executable rejects startup', async () => {
  const agent = createPikachuAgent({ binary: '/no/such/pikachu' })
  await assert.rejects(agent.session(), /ENOENT/)
  await agent.close()
})

test('ACP authentication errors reject session creation', async t => {
  const { agent } = await setup(t, () => 'unexpected', { provider: 'missing-fixture-provider' })
  await assert.rejects(agent.session(), /ACP -32000/)
})

test('shutdown interrupts a pending prompt and prevents reuse', { timeout: 10000 }, async t => {
  const { agent } = await setup(t, () => ({ name: 'write_file', input: { path: 'x', content: 'y' } }),
    { onPermission: () => new Promise(() => {}) })
  const session = await agent.session()
  const events = session.prompt('write')
  assert.equal((await events.next()).value.type, 'tool_call')
  await agent.close()
  await assert.rejects(events.next(), /closed/)
  await assert.rejects(collect(session), /closed/)
})

test('breaking the stream cancels the turn and releases the session', { timeout: 10000 }, async t => {
  const { agent } = await setup(t, requests => requests.length === 1
    ? { name: 'write_file', input: { path: 'x', content: 'y' } } : 'next',
    { onPermission: () => new Promise(() => {}) })
  const session = await agent.session()
  for await (const event of session.prompt('write')) {
    if (event.type === 'tool_call') break
  }
  assert.equal((await collect(session)).at(-1).stopReason, 'end_turn')
})
