import test from 'node:test'
import assert from 'node:assert/strict'
import { createServer } from 'node:http'
import { mkdirSync, mkdtempSync, writeFileSync, existsSync, rmSync } from 'node:fs'
import { resolve } from 'node:path'
import { tmpdir } from 'node:os'
import { createAgent } from 'libpikachu'

const collect = async events => {
  const result = []
  for await (const event of events) result.push(event)
  return result
}

async function fixture(t, steps, onPermission) {
  const home = mkdtempSync(resolve(tmpdir(), 'pika-'))
  const requests = []
  const server = createServer(async (req, res) => {
    if (req.method === 'GET') return res.end('{"data":[]}')
    let body = ''
    for await (const chunk of req) body += chunk
    requests.push(JSON.parse(body))
    const step = steps.shift()
    if (!step) return res.writeHead(400).end('unexpected request')
    res.writeHead(200, { 'Content-Type': 'text/event-stream' })
    const send = (delta, finish_reason) => res.write('data: ' + JSON.stringify({
      choices: [{ index: 0, delta, finish_reason }]
    }) + '\n\n')
    if (typeof step === 'string') {
      send({ content: step })
      if (step === 'wait') return
      send({}, 'stop')
    } else {
      const [name, input] = step
      send({ tool_calls: [{ index: 0, id: 'call_1', type: 'function',
        function: { name, arguments: JSON.stringify(input) } }] })
      send({}, 'tool_calls')
    }
    res.end('data: [DONE]\n\n')
  })
  await new Promise(done => server.listen(0, '127.0.0.1', done))
  const config = resolve(home, 'models.json')
  writeFileSync(config, JSON.stringify({ providers: { localtest: {
    api: 'openai-completions', baseUrl: 'http://127.0.0.1:' + server.address().port + '/v1',
    requiresKey: false, models: [{ id: 'coder', contextWindow: 100000, maxTokens: 4096 }]
  } } }))
  const agent = createAgent({ binary: resolve('../build/pikachu'), provider: 'localtest', model: 'coder',
    env: { HOME: home, SHELL: '/bin/sh', PIKACHU_MODELS_FILE: config }, onPermission })
  t.after(async () => {
    await agent.close()
    server.close()
    server.closeAllConnections()
    rmSync(home, { recursive: true, force: true })
  })
  mkdirSync(resolve(home, "work"))
  return { agent, home: resolve(home, "work"), requests }
}

test('separate sessions, conversation memory, model and shutdown', async t => {
  const { agent, home, requests } = await fixture(t, ['hello 🐣', 'again', 'fresh'])
  const a = await agent.session({ cwd: home })
  const b = await agent.session({ cwd: home })
  assert.notEqual(a.id, b.id)
  const result = await collect(a.prompt('unique123'))
  assert.equal(result[0].delta, 'hello 🐣')
  assert.equal(result.at(-1).stopReason, 'end_turn')
  await collect(a.prompt('continue'))
  await a.close()
  await collect(b.prompt('new'))
  assert.equal(requests[0].model, 'coder')
  assert.match(JSON.stringify(requests[1]), /unique123/)
  assert.doesNotMatch(JSON.stringify(requests[2]), /unique123/)
  await Promise.all([agent.close(), agent.close()])
  await assert.rejects(agent.session(), /closed/)
})

for (const decision of ['allow', 'reject', 'missing', 'throw']) {
  test('write permission ' + decision, async t => {
    const calls = []
    const { agent, home } = await fixture(t, [['write_file', { path: 'out.txt', content: 'ok' }], 'done'],
      decision === 'missing' ? undefined : async request => {
        calls.push(request)
        if (decision === 'throw') throw Error('denied')
        return decision
      })
    const s = await agent.session({ cwd: home })
    const events = await collect(s.prompt('write'))
    assert.equal(calls.length, decision === 'missing' ? 0 : 1)
    assert.equal(existsSync(resolve(home, 'out.txt')), decision === 'allow')
    assert.ok(events.some(e => e.type === 'tool' && e.kind === 'edit'))
    assert.ok(events.some(e => e.type === 'tool_update' && e.status === (decision === 'allow' ? 'completed' : 'failed')))
  })
}

test('MCP tool result reaches provider', async t => {
  const { agent, home, requests } = await fixture(t, [
    ['mcp', { action: 'call', tool: 'mcp__app__lookup', input: { tag: 'v1' } }], 'answer'
  ], p => p.toolCall.title === "app: lookup" ? "allow" : "reject")
  const s = await agent.session({ cwd: home, mcpServers: [
    { name: 'app', command: process.execPath, args: [resolve('examples/tools.js')] }
  ] })
  await collect(s.prompt('lookup'))
  assert.match(JSON.stringify(requests[1].messages.slice(-2)), /Released on Friday/)
})

test('concurrent prompts rejected, close interrupts a stream', async t => {
  const { agent, home } = await fixture(t, ['wait'])
  const s = await agent.session({ cwd: home })
  const stream = s.prompt('stream')
  assert.equal((await stream.next()).value.delta, 'wait')
  await assert.rejects(collect(s.prompt('busy')), /already/)
  await agent.close()
  await assert.rejects(stream.next(), /closed/)
})

test('spawn failure', async () => {
  const agent = createAgent({ binary: '/missing/pikachu', provider: 'fake' })
  await assert.rejects(agent.session(), /ENOENT/)
  await agent.close()
})

test('cancel during a permission request, then reuse session', { timeout: 8000 }, async t => {
  let session
  const { agent, home } = await fixture(t, [['write_file', { path: 'cancel.txt', content: 'no' }], 'ready'],
    () => {
      session.cancel()
      return new Promise(() => {})
    })
  session = await agent.session({ cwd: home })
  const events = await collect(session.prompt('write'))
  assert.equal(events.at(-1).stopReason, 'cancelled')
  assert.equal(existsSync(resolve(home, 'cancel.txt')), false)
  assert.equal((await collect(session.prompt('ready?'))).at(-1).stopReason, 'end_turn')
})
