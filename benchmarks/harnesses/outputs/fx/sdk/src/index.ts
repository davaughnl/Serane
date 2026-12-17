import { resolve } from 'node:path';
import { ReadableStream, type ReadableStreamDefaultController } from 'node:stream/web';
import { Transport, isObject, type Fields } from './transport.js';
import { startTools, type Tool } from './tools.js';

export type { Tool };

type NamedValue = { name: string; value: string };
export type McpServer =
  | { name: string; type: 'http'; url: string; headers?: NamedValue[] }
  | { name: string; type?: 'stdio'; command: string; args?: string[]; env?: NamedValue[] };

export type ToolContent =
  | { type: 'content'; content: { type: 'text'; text: string } }
  | { type: 'diff'; path: string; oldText: string | null; newText: string };

interface ToolCall {
  toolCallId: string;
  title: string;
  kind: string;
  rawInput: Record<string, unknown>;
}

export interface PermissionRequest {
  sessionId: string;
  toolCall: ToolCall & { content: ToolContent[] };
  options: { optionId: string; name: string; kind: string }[];
}

type Decision = 'allow' | 'reject';
export interface PikachuOptions {
  provider: string;
  model: string;
  binary?: string;
  cwd?: string;
  env?: Record<string, string>;
  onPermission?: (request: PermissionRequest) => Decision | Promise<Decision>;
  tools?: Tool[];
  mcpServers?: McpServer[];
}

export type PromptEvent =
  | { type: 'text_delta'; delta: string }
  | ({ type: 'tool_call' } & ToolCall)
  | { type: 'tool_update'; toolCallId: string; status: string; content?: ToolContent[] }
  | { type: 'done'; stopReason: string };

export interface Session {
  readonly id: string;
  prompt(text: string): AsyncIterable<PromptEvent>;
  cancel(): void;
}

export interface Pikachu {
  session(): Promise<Session>;
  close(): Promise<void>;
}

function toolCall(value: Fields): ToolCall | undefined {
  const { toolCallId, title, kind, rawInput } = value;
  if (typeof toolCallId === 'string' && typeof title === 'string' &&
      typeof kind === 'string' && isObject(rawInput)) {
    return { toolCallId, title, kind, rawInput };
  }
}

function event(update: Fields): PromptEvent | undefined {
  const { toolCallId, status, content } = update;
  switch (update.sessionUpdate) {
    case 'agent_message_chunk':
      if (isObject(content) && content.type === 'text' && typeof content.text === 'string') {
        return { type: 'text_delta', delta: content.text };
      }
      break;
    case 'tool_call': {
      const call = toolCall(update);
      if (call) return { type: 'tool_call', ...call };
      break;
    }
    case 'tool_call_update':
      if (typeof toolCallId === 'string' && typeof status === 'string') {
        return { type: 'tool_update', toolCallId, status, ...(Array.isArray(content) && { content }) };
      }
  }
}

interface Turn {
  controller: ReadableStreamDefaultController<PromptEvent>;
  cancelled: boolean;
}

function makeSession(id: string, rpc: Transport, turns: Map<string, Turn>): Session {
  function cancel() {
    const turn = turns.get(id);
    if (turn && !turn.cancelled) {
      turn.cancelled = true;
      rpc.cancel(id);
    }
  }

  async function* prompt(text: string): AsyncGenerator<PromptEvent> {
    if (turns.has(id)) throw new Error('A prompt is already running in this session');
    let finished: Promise<void>;
    const stream = new ReadableStream<PromptEvent>({
      start(controller) {
        turns.set(id, { controller, cancelled: false });
        finished = rpc.call('session/prompt', { sessionId: id, prompt: [{ type: 'text', text }] })
          .then(({ stopReason }) => {
            if (typeof stopReason !== 'string') throw new Error('Missing ACP stopReason');
            controller.enqueue({ type: 'done', stopReason });
            controller.close();
          })
          .catch(error => controller.error(error))
          .finally(() => turns.delete(id));
      },
      // Breaking out of for-await must not let a subsequent prompt consume stale updates.
      cancel() {
        cancel();
        return finished;
      },
    });
    yield* stream;
  }
  return { id, prompt, cancel };
}

export function createPikachu(options: PikachuOptions): Pikachu {
  for (const key of ['provider', 'model'] as const) {
    if (typeof options?.[key] !== 'string' || !options[key].trim()) {
      throw new TypeError(`Pikachu requires a nonempty ${key}`);
    }
  }
  const cwd = resolve(options.cwd ?? '.');
  const servers = [...(options.mcpServers ?? [])];
  const turns = new Map<string, Turn>();
  let adapter: Awaited<ReturnType<typeof startTools>> | undefined;
  let rpc: Transport | undefined;
  let ready: Promise<Transport> | undefined;
  let closing: Promise<void> | undefined;

  function checkOpen() {
    if (closing) throw new Error('Pikachu agent closed');
  }

  async function initialize(): Promise<Transport> {
    const env = { ...process.env, ...options.env };
    if (options.tools?.length) {
      // Keep the adapter's bearer token off HTTP proxies. Preserve a lone
      // exclusion list in both casings so neither shadows the other.
      const fallback = env.no_proxy || env.NO_PROXY || '';
      for (const key of ['no_proxy', 'NO_PROXY']) {
        const list = env[key] || fallback;
        env[key] = list.trim() === '*' || list.split(',').some(host => host.trim() === '127.0.0.1')
          ? list : ['127.0.0.1', list].filter(Boolean).join(',');
      }
      adapter = await startTools(options.tools);
      servers.push(adapter.server);
      checkOpen();
    }
    rpc = new Transport(options.binary ?? 'pikachu', [
      'acp', '--provider', options.provider, '--model', options.model, '--approvals', 'ask',
    ], cwd, env, {
      update({ sessionId, update }) {
        if (typeof sessionId !== 'string' || !isObject(update)) return;
        const turn = turns.get(sessionId);
        if (!turn || turn.cancelled) return;
        const next = event(update);
        if (next) turn.controller.enqueue(next);
      },
      async permission({ sessionId, toolCall: input, options: choices }) {
        if (typeof sessionId !== 'string' || !isObject(input)) return 'reject';
        const turn = turns.get(sessionId);
        const call = toolCall(input);
        if (!turn || turn.cancelled || !call) return 'reject';
        const decision = await options.onPermission?.({
          sessionId,
          toolCall: { ...call, content: Array.isArray(input.content) ? input.content : [] },
          options: Array.isArray(choices) ? choices : [],
        });
        return decision === 'allow' && !turn.cancelled && turns.get(sessionId) === turn ? 'allow' : 'reject';
      },
      disconnected() { void close().catch(() => {}); },
    });
    const result = await rpc.call('initialize', {
      protocolVersion: 1, clientCapabilities: {}, clientInfo: { name: 'libpikachu', version: '0.1.0' },
    });
    if (result.protocolVersion !== 1) throw new Error('Unsupported ACP protocol version');
    return rpc;
  }

  async function session(): Promise<Session> {
    checkOpen();
    const transport = await (ready ??= initialize().catch(error => {
      void close().catch(() => {});
      throw error;
    }));
    checkOpen();
    const { sessionId } = await transport.call('session/new', { cwd, mcpServers: servers });
    if (typeof sessionId !== 'string' || !sessionId) throw new Error('Missing ACP sessionId');
    return makeSession(sessionId, transport, turns);
  }

  function close(): Promise<void> {
    return closing ??= Promise.resolve().then(async () => {
      await rpc?.close();
      // startTools may still be binding a port when close() is called.
      await ready?.catch(() => {});
      await adapter?.close();
    });
  }

  return { session, close };
}
