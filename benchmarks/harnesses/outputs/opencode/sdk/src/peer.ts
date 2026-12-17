import { spawn } from 'node:child_process'
import { createInterface } from 'node:readline'
import type { AgentOptions, Permission } from './types.js'

export function connect(options: AgentOptions, cwd: string, update: (params: any) => void, onExit: () => void) {
  const args = ['acp', '--approvals', options.approvals ?? 'ask']
  if (options.provider) args.push('-p', options.provider)
  if (options.model) args.push('-m', options.model)
  const env = { ...process.env, ...options.env }
  if (options.tools && Object.keys(options.tools).length) {
    // Never send the bridge's bearer token to an HTTP proxy.
    const bypass = env.no_proxy || env.NO_PROXY
    env.no_proxy = bypass === '*' ? '*' : [bypass, '127.0.0.1'].filter(Boolean).join(',')
  }
  const child = spawn(options.binary ?? 'pikachu', args, { cwd, env })
  let diagnostic = ''
  child.stderr.setEncoding('utf8').on('data', data => { diagnostic = (diagnostic + data).slice(-4096) })
  const pending = new Map<number, { resolve(value: any): void; reject(error: Error): void }>()
  let serial = 0
  let failure: Error | undefined
  let finish!: () => void
  const closed = new Promise<void>(resolve => { finish = resolve })
  function stop(error = new Error('Session closed')) {
    if (!failure) {
      failure = error
      for (const request of pending.values()) request.reject(error)
      pending.clear()
      child.stdin.end()
      const timeout = setTimeout(() => child.kill('SIGKILL'), 1500)
      timeout.unref()
      closed.then(() => clearTimeout(timeout))
    }
    return closed
  }
  child.on('error', stop)
  child.stdin.on('error', stop)
  child.stdout.on('error', stop)
  child.stderr.on('error', stop)
  child.once('close', (code, signal) => {
    stop(new Error(`Pikachu exited (${signal ?? code}): ${diagnostic.trim()}`))
    onExit()
    finish()
  })
  function send(message: object) {
    if (!failure) child.stdin.write(JSON.stringify({ jsonrpc: '2.0', ...message }) + '\n')
  }
  async function permission(id: unknown, params: Permission) {
    let optionId = 'reject'
    try {
      const available = params.options.map(option => option.optionId)
      const choice = await options.onPermission?.(params)
      if (choice === 'cancel' || ((choice === 'allow' || choice === 'always') && available.includes(choice))) {
        optionId = choice
      }
    } catch { /* A failed policy must never grant access. */ }
    const outcome = optionId === 'cancel' ? { outcome: 'cancelled' } : { outcome: 'selected', optionId }
    send({ id, result: { outcome } })
  }
  const lines = createInterface({ input: child.stdout })
  lines.on('error', stop)
  lines.on('close', () => stop(new Error(`Pikachu closed ACP output: ${diagnostic.trim()}`)))
  lines.on('line', line => {
    if (failure) return
    try {
      const msg = JSON.parse(line)
      if (msg.jsonrpc !== '2.0') throw new Error()
      if (msg.method === 'session/update') return update(msg.params)
      if (msg.method === 'session/request_permission') return void permission(msg.id, msg.params)
      if (msg.method) {
        if (msg.id !== undefined) send({ id: msg.id, error: { code: -32601, message: 'Unknown request' } })
        return
      }
      const request = pending.get(msg.id)
      if (!request) return
      pending.delete(msg.id)
      if (msg.error) request.reject(new Error(`ACP ${msg.error.code}: ${msg.error.message}`))
      else request.resolve(msg.result)
    } catch {
      stop(new Error('Invalid ACP message from Pikachu'))
    }
  })
  return {
    stop,
    notify(method: string, params: object) { send({ method, params }) },
    call(method: string, params: object) {
      return new Promise<any>((resolve, reject) => {
        if (failure) return reject(failure)
        const id = ++serial
        pending.set(id, { resolve, reject })
        send({ id, method, params })
      })
    }
  }
}
