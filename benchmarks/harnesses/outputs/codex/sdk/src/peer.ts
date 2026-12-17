import { spawn } from 'node:child_process'
import { createInterface } from 'node:readline'

// Only this boundary deals with untyped JSON-RPC envelopes.
type Message = Record<string, any>
type Pending = { resolve: (result: Message) => void, reject: (error: Error) => void }

export class Peer {
  private child
  private next = 1
  private pending = new Map<number, Pending>()
  private stopped?: Error
  private exited: Promise<void>
  private diagnostics = ''
  onUpdate?: (params: Message) => void
  onPermission?: (params: Message) => Promise<string>

  constructor(binary: string, args: string[], env: NodeJS.ProcessEnv) {
    const child = this.child = spawn(binary, args, { env, stdio: 'pipe' })
    this.exited = new Promise(resolve => {
      child.once('close', (code, signal) => {
        this.close(new Error(`Pikachu exited (${signal ?? code}) ${this.diagnostics}`))
        resolve()
      })
    })
    const fail = (err: Error) => { void this.close(err) }
    child.on('error', fail)
    child.stdin.on('error', fail)
    child.stdout.on('error', fail)
    child.stderr.on('data', data => {
      this.diagnostics = (this.diagnostics + data).slice(-2048)
    })
    createInterface({ input: child.stdout }).on('line', line => {
      try { this.receive(JSON.parse(line)) }
      catch { fail(new Error('Invalid Pikachu ACP message')) }
    }).on('error', fail)
  }

  private receive({ method, params, result, error, id }: Message) {
    if (this.stopped) return
    if (!method) {
      const p = this.pending.get(id)
      this.pending.delete(id)
      if (error) p?.reject(new Error(error.message))
      else p?.resolve(result)
    } else if (method === 'session/update') {
      this.onUpdate?.(params)
    } else if (method === 'session/request_permission' && id != null) {
      const decide = this.onPermission?.(params) ?? Promise.resolve('reject')
      void decide.catch(() => 'reject').then(optionId => {
        this.send({ id, result: { outcome: { outcome: 'selected', optionId } } })
      })
    } else if (id != null) {
      this.send({ id, error: { code: -32601, message: 'Unsupported method' } })
    }
  }

  send(data: Message) {
    if (!this.stopped) this.child.stdin.write(JSON.stringify({ jsonrpc: '2.0', ...data }) + '\n')
  }

  request(method: string, params: Message): Promise<Message> {
    if (this.stopped) return Promise.reject(this.stopped)
    const id = this.next++
    return new Promise((resolve, reject) => {
      this.pending.set(id, { resolve, reject })
      this.send({ id, method, params })
    })
  }

  whenClosed() { return this.exited }

  close(error = new Error('Pikachu session closed')) {
    if (!this.stopped) {
      this.stopped = error
      for (const p of this.pending.values()) p.reject(error)
      this.pending.clear()
      this.child.stdin.end()
      const timer = setTimeout(() => this.child.kill('SIGKILL'), 2500)
      void this.exited.then(() => clearTimeout(timer))
    }
    return this.exited
  }
}
