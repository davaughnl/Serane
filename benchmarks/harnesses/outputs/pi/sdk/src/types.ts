export interface AgentOptions {
  executable?: string;
  provider?: string;
  model?: string;
  approvals?: "ask" | "auto" | "yolo";
  /** Overrides inherited environment variables. Set a value to undefined to omit it. */
  env?: Record<string, string | undefined>;
}

type Pair = { name: string; value: string };
export type McpServer =
  | { name: string; command: string; args?: string[]; env?: Pair[] }
  | { name: string; type: "http"; url: string; headers?: Pair[] };

export interface SessionOptions {
  cwd?: string;
  mcpServers?: McpServer[];
  onPermission?: (request: PermissionRequest) => Decision | Promise<Decision>;
}

export type Decision = "allow" | "always" | "reject" | "cancel";
export type ToolContent =
  | { type: "diff"; path: string; oldText: string | null; newText: string | null }
  | { type: "content"; content: { type: "text"; text: string } };

export interface ToolCall {
  toolCallId: string;
  title: string;
  kind: string;
  rawInput: unknown;
  content?: ToolContent[];
  locations?: { path: string }[];
}

export interface PermissionRequest {
  sessionId: string;
  toolCall: ToolCall;
  options: { optionId: Exclude<Decision, "cancel">; name: string; kind: string }[];
}

export interface TurnResult {
  stopReason: "end_turn" | "cancelled" | "refusal" | "max_tokens" | "max_turn_requests";
  usage: {
    inputTokens: number;
    outputTokens: number;
    totalTokens: number;
    cachedReadTokens: number;
    cachedWriteTokens: number;
    thoughtTokens?: number;
  };
}

export type AgentEvent =
  | { type: "text" | "thought"; delta: string }
  | ({ type: "tool_call"; status: "pending" } & ToolCall)
  | { type: "tool_update"; toolCallId: string; status: "in_progress" | "completed" | "failed"; content?: ToolContent[] }
  | { type: "usage"; used: number; size: number }
  | ({ type: "done" } & TurnResult);
