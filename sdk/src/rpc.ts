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

type Pending = { resolve(result: any): void; reject(reason: unknown): void };

/** How long after stdin is closed each signal follows, if the child is still running. */
const ESCALATION = [[1500, "SIGTERM"], [3000, "SIGKILL"]] as const;

/** Calls waiting for their replies, by the id they were sent with. */
class PendingCalls {
  private readonly waiting = new Map<number, Pending>();
  private lastId = 0;

  add<T>(send: (id: number) => void): Promise<T> {
    const id = ++this.lastId;
    return new Promise<T>((resolve, reject) => {
      this.waiting.set(id, { resolve, reject });
      try {
        send(id);
      } catch (error) {
        this.waiting.delete(id);
        reject(error);
      }
    });
  }

  /** Completes the call a reply answers. A reply nobody waits for is ignored. */
  settle({ id, result, error }: Message): void {
    if (typeof id !== "number") throw new Error("Invalid ACP response");
    const call = this.waiting.get(id);
    if (!call) return;
    this.waiting.delete(id);
    if (error) call.reject(new RpcError(error.code, error.message));
    else call.resolve(result);
  }

  rejectAll(reason: Error): void {
    for (const call of this.waiting.values()) call.reject(reason);
    this.waiting.clear();
  }
}

/** A JSON-RPC 2.0 peer over a child process's stdin and stdout, one message per line. */
export class Peer {
  private readonly child: ChildProcessWithoutNullStreams;
  private readonly calls = new PendingCalls();
  private readonly exited: Promise<void>;
  private failure?: Error;
  private stderrTail = "";

  constructor(binary: string, args: string[], env: NodeJS.ProcessEnv,
              private readonly receive: (message: Message) => void) {
    this.child = spawn(binary, args, { env });
    this.exited = new Promise(resolve => this.child.once("close", () => resolve()));
    this.listen();
  }

  send(message: Message): void {
    if (!this.failure) this.child.stdin.write(JSON.stringify({ jsonrpc: "2.0", ...message }) + "\n");
  }

  call<T>(method: string, params: unknown): Promise<T> {
    if (this.failure) return Promise.reject(this.failure);
    return this.calls.add<T>(id => this.send({ method, id, params }));
  }

  /** Fails pending calls, closes stdin and escalates to signals. The first reason given wins. */
  close(reason = new Error("Serane closed")): Promise<void> {
    if (!this.failure) {
      this.failure = reason;
      this.calls.rejectAll(reason);
      this.stopChild();
    }
    return this.exited;
  }

  /** Any stream failing, or the output ending, closes the peer. */
  private listen(): void {
    const { stdin, stdout, stderr } = this.child;
    stderr.setEncoding("utf8").on("data", chunk => { this.stderrTail = (this.stderrTail + chunk).slice(-4096); });
    const lines = createInterface({ input: stdout, crlfDelay: Infinity });
    const fail = (error: Error) => void this.close(error);
    for (const source of [this.child, stdin, stderr, lines]) source.on("error", fail);
    lines.on("close", () => fail(new Error(`Serane disconnected: ${this.stderrTail.trim()}`)));
    lines.on("line", line => {
      if (this.failure || !line.trim()) return;
      try {
        this.handle(JSON.parse(line));
      } catch (error) {
        fail(error as Error);
      }
    });
  }

  /** A message with a method is for the owner; any other answers one of our calls. */
  private handle(message: Message): void {
    if (message.method) this.receive(message);
    else this.calls.settle(message);
  }

  private stopChild(): void {
    this.child.stdin.end();
    const timers = ESCALATION.map(([delay, signal]) => setTimeout(() => this.child.kill(signal), delay));
    void this.exited.then(() => timers.forEach(clearTimeout));
  }
}
