import { resolve } from "node:path";
import { Peer } from "./rpc.js";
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

type Turn = { options: PromptOptions; text: string; cancelled: boolean; error?: unknown };

class Conversation implements Session {
  private active?: Turn;

  constructor(readonly id: string, private peer: Peer,
              private onPermission?: SessionOptions["onPermission"]) {}

  async prompt(text: string, options: PromptOptions = {}): Promise<Reply> {
    if (this.active) throw new Error("Session already running a prompt");
    options.signal?.throwIfAborted();
    const turn: Turn = this.active = { options, text: "", cancelled: false };
    const abort = () => this.cancel();
    options.signal?.addEventListener("abort", abort, { once: true });
    try {
      const result = await this.peer.call<Omit<Reply, "text">>("session/prompt", {
        sessionId: this.id, prompt: [{ type: "text", text }]
      });
      if ("error" in turn) throw turn.error;
      return { ...result, text: turn.text };
    } finally {
      options.signal?.removeEventListener("abort", abort);
      this.active = undefined;
    }
  }

  cancel() {
    if (!this.active || this.active.cancelled) return;
    this.active.cancelled = true;
    this.peer.send({ method: "session/cancel", params: { sessionId: this.id } });
  }

  update({ sessionUpdate, ...data }: any) {
    const turn = this.active;
    if (!turn || turn.cancelled) return;
    let event: AgentEvent;
    switch (sessionUpdate) {
      case "agent_message_chunk":
      case "agent_thought_chunk":
        if (data.content?.type !== "text") return;
        event = { type: sessionUpdate === "agent_message_chunk" ? "text" : "thought", text: data.content.text };
        if (event.type === "text") turn.text += event.text;
        break;
      case "tool_call":
      case "tool_call_update":
        event = { ...data, type: "tool" };
        break;
      default: return;
    }
    try {
      turn.options.onEvent?.(event);
    } catch (error) {
      turn.error = error;
      this.cancel();
    }
  }

  async decide(request: Permission): Promise<Decision> {
    const turn = this.active;
    if (!turn || turn.cancelled) return "reject";
    try {
      const offered = request.options.map(o => o.optionId);
      const answer = await this.onPermission?.(request);
      if (turn === this.active && !turn.cancelled &&
          (answer === "allow" || answer === "always") && offered.includes(answer)) return answer;
    } catch {
      // Permission UI unavailable: never infer approval.
    }
    return "reject";
  }
}

export class Serane {
  private peer: Peer;
  private sessions = new Map<string, Conversation>();

  private constructor(options: Options) {
    const args = ["acp", "--approvals", options.approvals ?? "auto"];
    if (options.provider) args.push("-s", options.provider);
    if (options.model) args.push("-m", options.model);
    if (options.effort) args.push("-e", options.effort);
    this.peer = new Peer(options.binary ?? "serane", args, { ...process.env, ...options.env },
      ({ id, method, params }) => {
        const session = this.sessions.get(params?.sessionId);
        if (method === "session/update") session?.update(params.update);
        else if (method === "session/request_permission" && id != null) {
          const decision = session?.decide(params) ?? Promise.resolve("reject");
          void decision.then(optionId => this.peer.send({
            id, result: { outcome: { outcome: "selected", optionId } }
          }));
        } else if (id != null) {
          this.peer.send({ id, error: { code: -32601, message: "Method not found" } });
        }
      });
  }

  static async connect(options: Options = {}): Promise<Serane> {
    const client = new Serane(options);
    const timeout = setTimeout(() => void client.peer.close(new Error("ACP initialization timed out")), 15000);
    try {
      const hello = await client.peer.call<{ protocolVersion: number }>("initialize", {
        protocolVersion: 1, clientCapabilities: {}
      });
      if (hello.protocolVersion !== 1) throw new Error("Expected ACP version 1");
      return client;
    } catch (error) {
      await client.close();
      throw error;
    } finally {
      clearTimeout(timeout);
    }
  }

  async createSession(options: SessionOptions = {}): Promise<Session> {
    const { sessionId } = await this.peer.call<{ sessionId: string }>("session/new", {
      cwd: resolve(options.cwd ?? "."), mcpServers: options.mcpServers ?? []
    });
    const session = new Conversation(sessionId, this.peer, options.onPermission);
    this.sessions.set(sessionId, session);
    return session;
  }

  close(): Promise<void> {
    this.sessions.clear();
    return this.peer.close();
  }
}
