import { spawn, type ChildProcessWithoutNullStreams } from "node:child_process";
import { createInterface } from "node:readline";
import type { AgentOptions, PermissionRequest } from "./types.js";

export class RpcError extends Error {
  constructor(readonly code: number, message: string) { super(message); }
}

interface Receiver {
  update(sessionId: string, update: unknown): void;
  permission(params: PermissionRequest): Promise<object>;
}

/** One full-duplex ACP connection. Server request IDs can overlap client IDs. */
export class Transport {
  private child: ChildProcessWithoutNullStreams;
  private sequence = 0;
  private pending = new Map<number, { resolve(value: any): void; reject(error: Error): void }>();
  private failure?: Error;
  private closed: Promise<void>;
  private stderr = "";

  constructor(options: AgentOptions, private receiver: Receiver) {
    const args = ["acp", "--approvals", options.approvals ?? "ask"];
    if (options.provider) args.push("-p", options.provider);
    if (options.model) args.push("-m", options.model);
    const child = this.child = spawn(options.executable ?? "pikachu", args, {
      env: { ...process.env, ...options.env }
    });
    this.closed = new Promise(resolve => child.once("close", (code, signal) => {
      this.stop(new Error(`Pikachu exited (${signal ?? code}): ${this.stderr.trim()}`));
      resolve();
    }));
    for (const emitter of [child, child.stdin, child.stdout, child.stderr]) {
      emitter.on("error", (error: Error) => this.stop(error));
    }
    child.stderr.setEncoding("utf8").on("data", data => {
      this.stderr = (this.stderr + data).slice(-4096);
    });
    const lines = createInterface({ input: child.stdout });
    lines.on("error", error => this.stop(error));
    lines.on("line", line => {
      if (this.failure) return;
      try {
        this.receive(JSON.parse(line));
      } catch (error) {
        this.stop(new Error("Invalid ACP message", { cause: error }));
      }
    });
    lines.on("close", () => {
      this.stop(new Error("Pikachu closed stdout: " + this.stderr.trim()));
    });
  }

  private receive(message: any) {
    const { id, method, params, result, error } = message;
    if (message.jsonrpc !== "2.0") throw new Error("Expected JSON-RPC 2.0");
    if (method) {
      if (id == null) {
        if (method === "session/update") this.receiver.update(params.sessionId, params.update);
      } else if (method === "session/request_permission") {
        void this.receiver.permission(params).then(
          result => this.send({ id, result }),
          () => this.send({ id, result: { outcome: { outcome: "cancelled" } } })
        );
      } else {
        this.send({ id, error: { code: -32601, message: "Unknown method" } });
      }
      return;
    }
    const entry = this.pending.get(id);
    if (!entry) return;
    this.pending.delete(id);
    if (error) entry.reject(new RpcError(error.code, error.message));
    else entry.resolve(result);
  }

  private send(message: object) {
    if (this.failure) return;
    try {
      this.child.stdin.write(JSON.stringify({ jsonrpc: "2.0", ...message }) + "\n");
    } catch (error) {
      this.stop(error as Error);
    }
  }

  request<T>(method: string, params: object): Promise<T> {
    return new Promise((resolve, reject) => {
      if (this.failure) return reject(this.failure);
      const id = ++this.sequence;
      this.pending.set(id, { resolve, reject });
      this.send({ id, method, params });
    });
  }

  cancel(sessionId: string) {
    this.send({ method: "session/cancel", params: { sessionId } });
  }

  private stop(error: Error) {
    if (this.failure) return;
    this.failure = error;
    for (const entry of this.pending.values()) entry.reject(error);
    this.pending.clear();
    this.child.stdin.end(); // ACP shuts down on EOF
    const timer = setTimeout(() => this.child.kill("SIGKILL"), 2000);
    timer.unref();
    void this.closed.then(() => clearTimeout(timer));
  }

  close(error = new Error("Pikachu agent closed")) {
    this.stop(error);
    return this.closed;
  }
}
