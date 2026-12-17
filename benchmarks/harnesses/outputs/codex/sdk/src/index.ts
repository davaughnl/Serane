import { resolve } from 'node:path'
import { Peer } from './peer.js'
export { serveTools, type Tool } from './tools.js'

export type Permission = {
  sessionId: string
  toolCall: { toolCallId: string, title: string, kind: string, rawInput: unknown, content: unknown[] }
  options: { optionId: string, name: string, kind: string }[]
}
export type Decision = 'allow' | 'always' | 'reject'
export type AgentOptions = {
  binary?: string
  provider: string
  model?: string
  env?: NodeJS.ProcessEnv
  approvals?: 'ask' | 'auto' | 'yolo'
  onPermission?: (request: Permission) => Decision | Promise<Decision>
}
export type SessionOptions = {
  cwd?: string
  mcpServers?: Array<
    { name: string, command: string, args?: string[], env?: { name: string, value: string }[] } |
    { name: string, type: 'http', url: string, headers?: { name: string, value: string }[] }
  >
}
export type Usage = {
  inputTokens: number, outputTokens: number, totalTokens: number,
  cachedReadTokens: number, cachedWriteTokens: number
}
export type AgentEvent =
  | { type: 'text' | 'thought', delta: string }
  | { type: 'tool', id: string, title: string, kind: string, input: unknown }
  | { type: 'tool_update', id: string, status: 'in_progress' | 'completed' | 'failed', content: unknown[] }
  | { type: 'done', stopReason: 'end_turn' | 'cancelled' | 'max_tokens' | 'max_turn_requests' | 'refusal', usage: Usage }

export interface Session {
  readonly id: string
  prompt(text: string): AsyncGenerator<AgentEvent, void>
  cancel(): void
  close(): Promise<void>
}
export interface Agent {
  session(options?: SessionOptions): Promise<Session>
  close(): Promise<void>
}

function conversation(peer: Peer, sessionId: string, options: AgentOptions): Session {
  let busy = false
  peer.onPermission = async params => {
    if (!busy || params.sessionId !== sessionId) return 'reject'
    const permission = params as Permission
    const allowed = permission.options.map(o => o.optionId)
    const answer = await options.onPermission?.(permission)
    return (answer === 'allow' || answer === 'always') && allowed.includes(answer) ? answer : 'reject'
  }
  function cancel() {
    if (busy) peer.send({ method: 'session/cancel', params: { sessionId } })
  }
  return {
    id: sessionId, cancel, close: () => peer.close(),
    async *prompt(text) {
      if (!text.trim()) throw new Error('Empty prompt')
      if (busy) throw new Error('Session already running a prompt')
      busy = true
      let wake: (() => void) | undefined
      let queue: AgentEvent[] = []
      let finished = false
      let failure: Error | undefined
      function push(event: AgentEvent) {
        queue.push(event)
        wake?.()
      }
      peer.onUpdate = ({ sessionId: sid, update: u }) => {
        if (sid !== sessionId) return
        switch (u.sessionUpdate) {
          case 'agent_message_chunk': push({ type: 'text', delta: u.content.text }); break
          case 'agent_thought_chunk': push({ type: 'thought', delta: u.content.text }); break
          case 'tool_call':
            push({ type: 'tool', id: u.toolCallId, title: u.title, kind: u.kind, input: u.rawInput })
            break
          case 'tool_call_update':
            push({ type: 'tool_update', id: u.toolCallId, status: u.status, content: u.content ?? [] })
        }
      }
      const turn = peer.request('session/prompt', { sessionId, prompt: [{ type: 'text', text }] })
        .then(r => {
          finished = true
          push({ type: 'done', stopReason: r.stopReason, usage: r.usage })
        }, err => {
          finished = true
          failure = err
          wake?.()
        })
      try {
        while (!finished || queue.length) {
          if (!queue.length) await new Promise<void>(resolve => { wake = resolve })
          const batch = queue
          queue = []
          yield* batch
        }
        if (failure) throw failure
      } finally {
        peer.onUpdate = undefined
        if (!finished) {
          cancel()
          const timeout = setTimeout(() => void peer.close(), 2500)
          await turn
          clearTimeout(timeout)
        }
        busy = false
      }
    }
  }
}

export function createAgent(options: AgentOptions): Agent {
  const peers = new Set<Peer>()
  let closing: Promise<void> | undefined
  const args = ['acp', '--provider', options.provider, '--approvals', options.approvals ?? 'ask']
  if (options.model) args.push('--model', options.model)
  return {
    async session({ cwd = process.cwd(), mcpServers = [] } = {}) {
      if (closing) throw new Error('Agent closed')
      const peer = new Peer(options.binary ?? 'pikachu', args, { ...process.env, ...options.env })
      peers.add(peer)
      void peer.whenClosed().then(() => peers.delete(peer))
      const timeout = setTimeout(() => void peer.close(new Error('Pikachu startup timed out')), 30000)
      try {
        const hello = await peer.request('initialize', { protocolVersion: 1, clientCapabilities: {} })
        if (hello.protocolVersion !== 1) throw new Error('Expected ACP 1')
        const { sessionId } = await peer.request('session/new', { cwd: resolve(cwd), mcpServers })
        if (!sessionId) throw new Error('Missing session id')
        return conversation(peer, sessionId, options)
      } catch (error) {
        await peer.close()
        throw error
      } finally { clearTimeout(timeout) }
    },
    close() {
      return closing ??= Promise.all([...peers].map(peer => peer.close())).then(() => {})
    }
  }
}
