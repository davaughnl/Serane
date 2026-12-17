export type Content =
  | { type: 'diff'; path: string; oldText: string | null; newText: string | null }
  | { type: 'content'; content: { type: 'text'; text: string } }

export interface ToolCall {
  toolCallId: string
  title: string
  kind: string
  rawInput: Record<string, unknown>
}

export interface Permission {
  sessionId: string
  toolCall: ToolCall & { content: Content[] }
  options: { optionId: string; kind: string; name: string }[]
}

export interface Usage {
  inputTokens: number
  outputTokens: number
  totalTokens: number
  cachedReadTokens: number
  cachedWriteTokens: number
  thoughtTokens?: number
}

export type AgentEvent =
  | { type: 'text_delta' | 'thought_delta'; delta: string }
  | ({ type: 'tool_call'; status: 'pending'; locations?: { path: string }[] } & ToolCall)
  | { type: 'tool_call_update'; toolCallId: string; status: 'in_progress' | 'completed' | 'failed'; content?: Content[] }
  | { type: 'usage_update'; used: number; size: number }
  | { type: 'done'; stopReason: 'end_turn' | 'max_tokens' | 'max_turn_requests' | 'refusal' | 'cancelled'; usage: Usage }

export type Decision = 'allow' | 'always' | 'reject' | 'cancel'
export interface Tool {
  description: string
  inputSchema: { type: 'object'; [key: string]: unknown }
  /** Validate untrusted input and enforce application authorization here. */
  execute(input: Record<string, unknown>, signal: AbortSignal): string | Promise<string>
}

export interface AgentOptions {
  provider?: string
  model?: string
  binary?: string
  cwd?: string
  env?: Record<string, string | undefined>
  approvals?: 'ask' | 'auto' | 'yolo'
  onPermission?(request: Permission): Decision | Promise<Decision>
  tools?: Record<string, Tool>
}

export interface Session {
  readonly id: string
  prompt(text: string): AsyncIterable<AgentEvent>
  cancel(): void
  close(): Promise<void>
}

export interface Agent {
  session(options?: { cwd?: string }): Promise<Session>
  close(): Promise<void>
}
