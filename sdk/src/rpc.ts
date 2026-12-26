import { spawn, type ChildProcessWithoutNullStreams } from "node:child_process";
import { createInterface } from "node:readline";

export type Message = {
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

/** A JSON-RPC 2.0 peer over a child process's stdin and stdout, one message per line. */
export class Peer {
  private readonly child: ChildProcessWithoutNullStreams;
  private readonly calls = new Map<number, { resolve(result: any): void; reject(reason: unknown): void }>();
  private readonly exited: Promise<void>;
  private lastId = 0;
  private failure?: Error;

  constructor(binary: string, args: string[], env: NodeJS.ProcessEnv, receive: (message: Message) => void) {
    const child = this.child = spawn(binary, args, { env });
    this.exited = new Promise(resolve => child.once("close", () => resolve()));
    let stderr = "";
    child.stderr.setEncoding("utf8").on("data", chunk => { stderr = (stderr + chunk).slice(-4096); });
    const lines = createInterface({ input: child.stdout, crlfDelay: Infinity });
    const fail = (error: Error) => void this.close(error);
    for (const source of [child, child.stdin, child.stderr, lines]) source.on("error", fail);
    lines.on("close", () => fail(new Error(`Serane disconnected: ${stderr.trim()}`)));
    lines.on("line", line => {
      if (this.failure || !line.trim()) return;
      try {
        const message: Message = JSON.parse(line);
        if (message.method) return receive(message);
        if (typeof message.id !== "number") throw new Error("Invalid ACP response");
        const call = this.calls.get(message.id);
        if (!call) return;
        this.calls.delete(message.id);
        if (message.error) call.reject(new RpcError(message.error.code, message.error.message));
        else call.resolve(message.result);
      } catch (error) {
        fail(error as Error);
      }
    });
  }

  send(message: Message): void {
    if (!this.failure) this.child.stdin.write(JSON.stringify({ jsonrpc: "2.0", ...message }) + "\n");
  }

  call<T>(method: string, params: unknown): Promise<T> {
    if (this.failure) return Promise.reject(this.failure);
    const id = ++this.lastId;
    return new Promise<T>((resolve, reject) => {
      this.calls.set(id, { resolve, reject });
      try {
        this.send({ method, id, params });
      } catch (error) {
        this.calls.delete(id);
        reject(error);
      }
    });
  }

  /** Fails pending calls, closes stdin and escalates to signals. The first reason given wins. */
  close(reason = new Error("Serane closed")): Promise<void> {
    if (!this.failure) {
      this.failure = reason;
      for (const call of this.calls.values()) call.reject(reason);
      this.calls.clear();
      this.child.stdin.end();
      const timers = [setTimeout(() => this.child.kill("SIGTERM"), 1500),
        setTimeout(() => this.child.kill("SIGKILL"), 3000)];
      void this.exited.then(() => timers.forEach(clearTimeout));
    }
    return this.exited;
  }
}
