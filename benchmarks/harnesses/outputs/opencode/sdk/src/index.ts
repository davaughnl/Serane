import { resolve } from 'node:path'
import { Readable } from 'node:stream'
import { connect } from './peer.js'
import { serveTools } from './tools.js'
import type { Agent, AgentOptions, AgentEvent, Session } from './types.js'

export type * from './types.js'

function eventFrom({ sessionUpdate, ...data }: any): AgentEvent | undefined {
  switch (sessionUpdate) {
    case 'agent_message_chunk':
    case 'agent_thought_chunk':
      if (data.content.type !== 'text') return
      return { type: sessionUpdate === 'agent_message_chunk' ? 'text_delta' : 'thought_delta', delta: data.content.text }
    case 'tool_call':
    case 'tool_call_update':
    case 'usage_update':
      return { ...data, type: sessionUpdate }
  }
}

export function createPikachuAgent(options: AgentOptions = {}): Agent {
  const sessions = new Set<() => Promise<void>>()
  let closing: Promise<void> | undefined
  return {
    async session({ cwd = options.cwd ?? process.cwd() } = {}): Promise<Session> {
      if (closing) throw new Error('Agent closed')
      cwd = resolve(cwd)
      let stream: Readable | undefined
      let id: string | undefined
      let bridge: Awaited<ReturnType<typeof serveTools>> | undefined
      const peer = connect(options, cwd, params => {
        if (!stream || params.sessionId !== id) return
        const event = eventFrom(params.update)
        if (event) stream.push(event)
      }, () => {
        bridge?.close()
        sessions.delete(close)
      })
      function cancel() {
        if (stream) peer.notify('session/cancel', { sessionId: id })
      }
      function close() {
        cancel()
        return peer.stop()
      }
      sessions.add(close)
      const timer = setTimeout(() => peer.stop(new Error('Pikachu startup timed out')), 30000)
      try {
        const hello = await peer.call('initialize', { protocolVersion: 1, clientCapabilities: {} })
        if (hello?.protocolVersion !== 1) throw new Error('Expected ACP version 1')
        if (options.tools && Object.keys(options.tools).length) bridge = await serveTools(options.tools)
        const result = await peer.call('session/new', { cwd, mcpServers: bridge ? [bridge.config] : [] })
        if (typeof result?.sessionId !== 'string' || !result.sessionId) throw new Error('Missing ACP session ID')
        id = result.sessionId
        return { id: result.sessionId, prompt, cancel, close }
      } catch (error) {
        await close()
        bridge?.close()
        throw error
      } finally {
        clearTimeout(timer)
      }

      async function* prompt(text: string): AsyncGenerator<AgentEvent> {
        if (stream) throw new Error('A prompt is already running in this session')
        if (typeof text !== 'string' || !text.trim()) throw new TypeError('Expected a non-empty prompt')
        const events = stream = new Readable({ objectMode: true, read() {} })
        const turn = peer.call('session/prompt', { sessionId: id, prompt: [{ type: 'text', text }] })
          .then(result => {
            if (!result?.stopReason) throw new Error('Invalid ACP prompt response')
            events.push({ ...result, type: 'done' })
            events.push(null)
          })
          .catch(error => events.destroy(error))
          .finally(() => { stream = undefined })
        try {
          yield* events
        } finally {
          // Breaking iteration must not leave an unattended turn running.
          if (stream === events) {
            cancel()
            const timeout = setTimeout(close, 2000)
            await turn
            clearTimeout(timeout)
          }
        }
      }
    },
    close() {
      return closing ??= Promise.all(Array.from(sessions, close => close())).then(() => {})
    }
  }
}
