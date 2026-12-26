import { resolve } from "node:path";
import { Peer, type Message } from "./rpc.js";

export { RpcError } from "./rpc.js";

export interface Options {
  binary?: string;
  provider?: string;
  model?: string;
  effort?: string;
  approvals?: "auto" | "ask" | "read" | "sudo";
  env?: Record<string, string | undefined>;
}

type Pair = { name: string; value: string };
export type McpServer =
  | { name: string; command: string; args?: string[]; env?: Pair[] }
  | { name: string; type: "http"; url: string; headers?: Pair[] };
export type ToolContent =
  | { type: "content"; content: { type: "text"; text: string } }
  | { type: "diff"; path: string; oldText: string | null; newText: string };
export interface ToolCall {
  toolCallId: string;
  title: string;
  kind: string;
  rawInput: unknown;
  locations?: { path: string }[];
  content?: ToolContent[];
}
export type Decision = "allow" | "always" | "reject";
export interface Permission {
  sessionId: string;
  toolCall: ToolCall;
  options: { optionId: Decision; name: string; kind: string }[];
}
export interface SessionOptions {
  cwd?: string;
  mcpServers?: McpServer[];
  onPermission?: (request: Permission) => Decision | Promise<Decision>;
}
export type AgentEvent =
  | { type: "text"; text: string }
  | { type: "thought"; text: string }
  | ({ type: "tool"; status: "pending" } & ToolCall)
  | { type: "tool"; toolCallId: string; status: "in_progress" | "completed" | "failed"; content?: ToolContent[] };
export interface PromptOptions {
  onEvent?: (event: AgentEvent) => void;
  signal?: AbortSignal;
}
export interface Reply {
  text: string;
  stopReason: "end_turn" | "max_tokens" | "max_turn_requests" | "refusal" | "cancelled";
  usage?: {
    inputTokens: number;
    outputTokens: number;
    totalTokens: number;
    cachedReadTokens: number;
    cachedWriteTokens: number;
    thoughtTokens?: number;
  };
}
export interface Session {
  readonly id: string;
  prompt(text: string, options?: PromptOptions): Promise<Reply>;
  cancel(): void;
}

type Turn = { onEvent: PromptOptions["onEvent"]; text: string; cancelled: boolean; failure?: { error: unknown } };

// The event a `session/update` stands for; undefined for kinds the SDK does not report.
function eventOf({ sessionUpdate, ...data }: any): AgentEvent | undefined {
  if (sessionUpdate === "tool_call" || sessionUpdate === "tool_call_update") return { ...data, type: "tool" };
  const chunk = sessionUpdate === "agent_message_chunk" ? "text"
    : sessionUpdate === "agent_thought_chunk" ? "thought" : undefined;
  if (chunk && data.content?.type === "text") return { type: chunk, text: data.content.text };
  return undefined;
}

// The `serane acp` command line for these options.
function agentArgs({ approvals, provider, model, effort }: Options): string[] {
  const flags = [["-s", provider], ["-m", model], ["-e", effort]] as const;
  return ["acp", "--approvals", approvals ?? "auto", ...flags.flatMap(([flag, value]) => value ? [flag, value] : [])];
}

class Conversation implements Session {
  private turn?: Turn;

  constructor(readonly id: string, private peer: Peer, private onPermission: SessionOptions["onPermission"]) {}

  async prompt(text: string, { onEvent, signal }: PromptOptions = {}): Promise<Reply> {
    if (this.turn) throw new Error("Session already running a prompt");
    signal?.throwIfAborted();
    const turn: Turn = this.turn = { onEvent, text: "", cancelled: false };
    const abort = () => this.cancel();
    signal?.addEventListener("abort", abort, { once: true });
    try {
      const result = await this.peer.call<Omit<Reply, "text">>("session/prompt", {
        sessionId: this.id, prompt: [{ type: "text", text }]
      });
      if (turn.failure) throw turn.failure.error;
      return { ...result, text: turn.text };
    } finally {
      signal?.removeEventListener("abort", abort);
      this.turn = undefined;
    }
  }

  cancel(): void {
    const turn = this.liveTurn();
    if (!turn) return;
    turn.cancelled = true;
    this.peer.send({ method: "session/cancel", params: { sessionId: this.id } });
  }

  update(update: any): void {
    const turn = this.liveTurn();
    if (!turn) return;
    const event = eventOf(update);
    if (event) this.deliver(turn, event);
  }

  // A listener that throws cancels the turn, and prompt() rethrows what it threw.
  private deliver(turn: Turn, event: AgentEvent): void {
    if (event.type === "text") turn.text += event.text;
    try {
      turn.onEvent?.(event);
    } catch (error) {
      turn.failure = { error };
      this.cancel();
    }
  }

  /** Answers a permission request. Anything short of a clear, timely, offered approval rejects. */
  async decide(request: Permission): Promise<Decision> {
    const turn = this.liveTurn();
    if (!turn) return "reject";
    try {
      const offered = request.options.map(option => option.optionId);
      const answer = await this.onPermission?.(request);
      const approved = (answer === "allow" || answer === "always") && offered.includes(answer);
      if (approved && this.liveTurn() === turn) return answer;
    } catch {
      // A broken permission UI never counts as approval.
    }
    return "reject";
  }

  private liveTurn(): Turn | undefined {
    return this.turn?.cancelled ? undefined : this.turn;
  }
}

/** One `serane acp` process and the sessions running in it. */
export class Serane {
  private readonly peer: Peer;
  private readonly sessions = new Map<string, Conversation>();

  private constructor(options: Options) {
    const { binary, env } = options;
    this.peer = new Peer(binary ?? "serane", agentArgs(options), { ...process.env, ...env }, message => this.receive(message));
  }

  static async connect(options: Options = {}): Promise<Serane> {
    const client = new Serane(options);
    try {
      await client.initialize();
      return client;
    } catch (error) {
      await client.close();
      throw error;
    }
  }

  private async initialize(): Promise<void> {
    const timeout = setTimeout(() => void this.peer.close(new Error("ACP initialization timed out")), 15_000);
    try {
      const hello = await this.peer.call<{ protocolVersion: number }>("initialize", {
        protocolVersion: 1, clientCapabilities: {}
      });
      if (hello.protocolVersion !== 1) throw new Error("Expected ACP version 1");
    } finally {
      clearTimeout(timeout);
    }
  }

  async createSession({ cwd, mcpServers, onPermission }: SessionOptions = {}): Promise<Session> {
    const { sessionId } = await this.peer.call<{ sessionId: string }>("session/new", {
      cwd: resolve(cwd ?? "."), mcpServers: mcpServers ?? []
    });
    const session = new Conversation(sessionId, this.peer, onPermission);
    this.sessions.set(sessionId, session);
    return session;
  }

  close(): Promise<void> {
    this.sessions.clear();
    return this.peer.close();
  }

  private receive({ id, method, params }: Message): void {
    const session = this.sessions.get(params?.sessionId);
    if (method === "session/update") session?.update(params.update);
    else if (id == null) return;
    else if (method === "session/request_permission") void this.answer(id, session, params);
    else this.peer.send({ id, error: { code: -32601, message: "Method not found" } });
  }

  // A request for a session this client doesn't know is rejected.
  private async answer(id: number | string, session: Conversation | undefined, request: Permission): Promise<void> {
    const optionId = await (session?.decide(request) ?? "reject");
    this.peer.send({ id, result: { outcome: { outcome: "selected", optionId } } });
  }
}
