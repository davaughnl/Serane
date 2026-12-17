import { resolve } from "node:path";
import { Transport } from "./transport.js";
import type { AgentEvent, AgentOptions, PermissionRequest, SessionOptions, TurnResult } from "./types.js";

export * from "./types.js";
export { RpcError } from "./transport.js";
export { serveTools, type Tool } from "./tools.js";

export interface Agent {
  session(options?: SessionOptions): Promise<Session>;
  close(): Promise<void>;
}

export interface Session {
  readonly id: string;
  /** Starts on iteration. Breaking early requests cancellation. */
  stream(prompt: string): AsyncGenerator<AgentEvent>;
  prompt(prompt: string): Promise<TurnResult & { text: string }>;
  cancel(): void;
}

function decode(update: any): AgentEvent | undefined {
  switch (update.sessionUpdate) {
    case "agent_message_chunk": return { type: "text", delta: update.content.text };
    case "agent_thought_chunk": return { type: "thought", delta: update.content.text };
    case "tool_call": return { ...update, type: "tool_call" };
    case "tool_call_update": return { ...update, type: "tool_update" };
    case "usage_update": return { type: "usage", used: update.used, size: update.size };
  }
}

interface ActiveTurn {
  emit(event: AgentEvent): void;
  permission?: SessionOptions["onPermission"];
  cancelled: boolean;
}

export async function createAgent(options: AgentOptions = {}): Promise<Agent> {
  const active = new Map<string, ActiveTurn>();
  const rpc = new Transport(options, {
    update(id, update) {
      const event = decode(update);
      if (event) active.get(id)?.emit(event);
    },
    async permission(request: PermissionRequest) {
      const turn = active.get(request.sessionId);
      let choice = "reject";
      try {
        if (turn && !turn.cancelled) choice = await turn.permission?.(request) ?? "reject";
      } catch { /* deny on handler failure */ }
      if (choice === "cancel" || !turn || turn.cancelled || active.get(request.sessionId) !== turn)
        return { outcome: { outcome: "cancelled" } };
      const valid = request.options.some(option => option.optionId === choice);
      return { outcome: { outcome: "selected", optionId: valid ? choice : "reject" } };
    }
  });
  const deadline = setTimeout(() => { void rpc.close(new Error("Pikachu ACP initialization timed out")); }, 15000);
  try {
    const init = await rpc.request<{ protocolVersion: number }>("initialize", {
      protocolVersion: 1, clientCapabilities: {}
    });
    if (init.protocolVersion !== 1) throw new Error("Expected ACP protocol version 1");
  } catch (error) {
    await rpc.close();
    throw error;
  } finally {
    clearTimeout(deadline);
  }

  return {
    close: () => rpc.close(),
    async session({ cwd = ".", mcpServers = [], onPermission } = {}) {
      const { sessionId: id } = await rpc.request<{ sessionId: string }>("session/new", {
        cwd: resolve(cwd), mcpServers
      });
      if (!id) throw new Error("Missing ACP session ID");

      function cancel() {
        const turn = active.get(id);
        if (turn && !turn.cancelled) {
          turn.cancelled = true;
          rpc.cancel(id);
        }
      }

      async function* stream(prompt: string): AsyncGenerator<AgentEvent> {
        if (active.has(id)) throw new Error("A prompt is already running in this session");
        const queue: AgentEvent[] = [];
        let wake: (() => void) | undefined;
        let failure: unknown;
        let finished = false;
        function emit(event: AgentEvent) {
          queue.push(event);
          wake?.();
        }
        active.set(id, { emit, permission: onPermission, cancelled: false });
        function finish() {
          finished = true;
          active.delete(id);
          wake?.();
        }
        const settled = rpc.request<TurnResult>("session/prompt", {
          sessionId: id, prompt: [{ type: "text", text: prompt }]
        }).then(
          result => { finish(); emit({ ...result, type: "done" }); },
          error => { failure = error; finish(); }
        );

        try {
          while (!finished || queue.length) {
            if (!queue.length) await new Promise<void>(resolve => { wake = resolve; });
            for (const event of queue.splice(0)) yield event;
          }
          if (failure) throw failure;
        } finally {
          if (!finished) cancel();
          await settled;
        }
      }

      return {
        id, stream, cancel,
        async prompt(input) {
          let text = "";
          for await (const event of stream(input)) {
            if (event.type === "text") text += event.delta;
            if (event.type === "done") return { text, stopReason: event.stopReason, usage: event.usage };
          }
          throw new Error("Missing prompt result");
        }
      };
    }
  };
}
