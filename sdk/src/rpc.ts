import { spawn, type ChildProcessWithoutNullStreams } from "node:child_process";
import { createInterface } from "node:readline";

type Message = {
  id?: number | string;
  method?: string;
  params?: any;
  result?: unknown;
  error?: { code: number; message: string };
};

export class RpcError extends Error {
  constructor(public readonly code: number, message: string) {
    super(message);
  }
}

export class Peer {
  private child: ChildProcessWithoutNullStreams;
  private next = 0;
  private pending = new Map<number, {
    resolve: (result: any) => void;
    reject: (reason: Error) => void;
  }>();
  private failure?: Error;
  private closed: Promise<void>;

  constructor(binary: string, args: string[], env: NodeJS.ProcessEnv,
              receive: (message: Message) => void) {
    const child = this.child = spawn(binary, args, { env });
    let diagnostics = "";
    child.stderr.setEncoding("utf8").on("data", chunk => {
      diagnostics = (diagnostics + chunk).slice(-4096);
    });
    const lines = createInterface({ input: child.stdout, crlfDelay: Infinity });
    this.closed = new Promise(resolve => child.once("close", () => resolve()));
    const fail = (error: Error) => void this.close(error);
    child.on("error", fail);
    child.stdin.on("error", fail);
    child.stderr.on("error", fail);
    lines.on("error", fail);
    lines.on("close", () => fail(new Error(`Pikachu disconnected: ${diagnostics.trim()}`)));
    lines.on("line", line => {
      if (this.failure || !line.trim()) return;
      try {
        const msg: Message = JSON.parse(line);
        if (msg.method) return receive(msg);
        if (typeof msg.id !== "number") throw new Error("Invalid ACP response");
        const call = this.pending.get(msg.id);
        if (!call) return;
        // A null result is valid JSON-RPC. A missing or ambiguous outcome is not.
        const hasError = "error" in msg;
        if (hasError === ("result" in msg) ||
            (hasError && (!Number.isInteger(msg.error?.code) || typeof msg.error?.message !== "string"))) {
          throw new Error("Invalid ACP response outcome");
        }
        this.pending.delete(msg.id);
        if (msg.error) call.reject(new RpcError(msg.error.code, msg.error.message));
        else call.resolve(msg.result);
      } catch (error) {
        fail(error as Error);
      }
    });
  }

  send(message: Message) {
    if (!this.failure)
      this.child.stdin.write(JSON.stringify({ jsonrpc: "2.0", ...message }) + "\n");
  }

  call<T>(method: string, params: unknown): Promise<T> {
    if (this.failure) return Promise.reject(this.failure);
    const id = ++this.next;
    return new Promise((resolve, reject) => {
      this.pending.set(id, { resolve, reject });
      try {
        this.send({ method, id, params });
      } catch (error) {
        this.pending.delete(id);
        reject(error);
      }
    });
  }

  close(reason = new Error("Pikachu closed")) {
    if (!this.failure) {
      this.failure = reason;
      for (const call of this.pending.values()) call.reject(reason);
      this.pending.clear();
      this.child.stdin.end();
      const terminate = setTimeout(() => this.child.kill("SIGTERM"), 1500);
      const force = setTimeout(() => this.child.kill("SIGKILL"), 3000);
      void this.closed.then(() => {
        clearTimeout(terminate);
        clearTimeout(force);
      });
    }
    return this.closed;
  }
}
