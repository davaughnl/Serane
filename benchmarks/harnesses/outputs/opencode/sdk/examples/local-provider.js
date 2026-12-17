import { once } from 'node:events'
import { createServer } from 'node:http'
import { mkdir, mkdtemp, rm, writeFile } from 'node:fs/promises'
import { tmpdir } from 'node:os'
import { join } from 'node:path'
import { fileURLToPath } from 'node:url'

// A scripted Chat Completions endpoint for exercising the real C++ tool loop.
export async function fixture(reply) {
  const home = await mkdtemp(join(tmpdir(), 'pikachu-'))
  const cwd = join(home, 'project')
  await mkdir(cwd)
  const requests = []
  const server = createServer(async (req, res) => {
    if (req.method === 'GET') return res.end(JSON.stringify({ data: [{ id: 'demo' }] }))
    let body = ''
    for await (const chunk of req.setEncoding('utf8')) body += chunk
    requests.push(JSON.parse(body))
    const message = reply(requests)
    res.setHeader('Content-Type', 'text/event-stream')
    function chunk(delta, finish_reason = null) {
      res.write(`data: ${JSON.stringify({ choices: [{ index: 0, delta, finish_reason }] })}\n\n`)
    }
    chunk({ role: 'assistant' })
    if (typeof message === 'string') {
      chunk({ content: message })
      chunk({}, 'stop')
    } else {
      chunk({ tool_calls: [{ index: 0, id: `call_${requests.length}`, type: 'function',
        function: { name: message.name, arguments: JSON.stringify(message.input) } }] })
      chunk({}, 'tool_calls')
    }
    res.end('data: [DONE]\n\n')
  })
  server.listen(0, '127.0.0.1')
  await once(server, 'listening')
  const config = join(home, 'models.json')
  await writeFile(config, JSON.stringify({ providers: { fixture: {
    name: 'Offline', api: 'openai-completions', requiresKey: false,
    baseUrl: `http://127.0.0.1:${server.address().port}/v1`, models: [{ id: 'demo' }]
  } } }))
  return {
    options: {
      cwd, provider: 'fixture', model: 'demo',
      binary: process.env.PIKACHU_BIN ?? fileURLToPath(new URL('../../build/pikachu', import.meta.url)),
      env: { HOME: home, SHELL: '/bin/sh', PIKACHU_MODELS_FILE: config, PIKACHU_USAGE_LOG: 'off',
        NO_PROXY: '127.0.0.1', no_proxy: '127.0.0.1' }
    },
    requests,
    async close() {
      server.close()
      server.closeAllConnections()
      await rm(home, { recursive: true, force: true })
    }
  }
}
