import { spawn, type ChildProcessWithoutNullStreams } from 'node:child_process';
import { createInterface } from 'node:readline';

export type Fields = Record<string, unknown>;
export function isObject(value: unknown): value is Fields {
  return typeof value === 'object' && value !== null && !Array.isArray(value);
}

interface Pending {
  resolve(result: Fields): void;
  reject(error: Error): void;
}

interface Handlers {
  update(params: Fields): void;
  permission(params: Fields): Promise<'allow' | 'reject'>;
  disconnected(): void;
}

// Both peers issue requests. Only responses without a method belong to pending.
export class Transport {
  private readonly child: ChildProcessWithoutNullStreams;
  private readonly exited: Promise<void>;
  private readonly pending = new Map<number, Pending>();
  private nextId = 1;
  private failure?: Error;

  constructor(binary: string, args: string[], cwd: string, env: NodeJS.ProcessEnv,
              private readonly handlers: Handlers) {
    const child = this.child = spawn(binary, args, { cwd, env });
    let stderr = '';
    child.stderr.setEncoding('utf8').on('data', chunk => {
      stderr = (stderr + chunk).slice(-4096);
    });
    this.exited = new Promise(resolve => {
      child.once('close', (code, signal) => {
        resolve();
        this.stop(new Error(`pikachu acp exited (${signal ?? code}): ${stderr.trim()}`));
      });
    });
    const fail = (error: Error) => this.stop(error);
    child.on('error', fail);
    child.stdin.on('error', fail);
    child.stderr.on('error', fail);
    const lines = createInterface({ input: child.stdout, crlfDelay: Infinity });
    lines.on('error', fail);
    lines.on('line', line => {
      if (this.failure || !line.trim()) return;
      try {
        this.receive(JSON.parse(line));
      } catch (cause) {
        this.stop(new Error('Invalid JSON-RPC message from pikachu acp', { cause }));
      }
    });
    // A peer can close stdout without actually exiting.
    lines.on('close', () => {
      const timer = setTimeout(() => this.stop(new Error(`pikachu acp closed stdout: ${stderr.trim()}`)), 100);
      void this.exited.then(() => clearTimeout(timer));
    });
  }

  private stop(error: Error): void {
    if (this.failure) return;
    this.failure = error;
    for (const request of this.pending.values()) request.reject(error);
    this.pending.clear();
    this.child.stdin.end();
    const timer = setTimeout(() => this.child.kill('SIGKILL'), 1000);
    void this.exited.then(() => clearTimeout(timer));
    this.handlers.disconnected();
  }

  close(): Promise<void> {
    this.stop(new Error('Pikachu agent closed'));
    return this.exited;
  }

  private send(message: Fields): void {
    if (this.failure) return;
    this.child.stdin.write(JSON.stringify({ jsonrpc: '2.0', ...message }) + '\n');
  }

  call(method: string, params: Fields): Promise<Fields> {
    if (this.failure) return Promise.reject(this.failure);
    const id = this.nextId++;
    return new Promise((resolve, reject) => {
      this.pending.set(id, { resolve, reject });
      try {
        this.send({ id, method, params });
      } catch (error) {
        this.pending.delete(id);
        reject(error);
      }
    });
  }

  cancel(sessionId: string): void {
    this.send({ method: 'session/cancel', params: { sessionId } });
  }

  private receive(message: unknown): void {
    if (!isObject(message)) throw new Error('Expected a JSON-RPC object');
    const { id, method, params, result, error } = message;
    if (method !== undefined) {
      if (method === 'session/update' && isObject(params)) this.handlers.update(params);
      if (id === undefined) return;
      if (method === 'session/request_permission' && isObject(params)) {
        const choices = Array.isArray(params.options) ? params.options : [];
        const option = (kind: string) => choices.find(item => isObject(item) &&
          item.kind === kind && typeof item.optionId === 'string')?.optionId;
        const allow = option('allow_once');
        const reject = option('reject_once');
        void this.handlers.permission(params).catch(() => 'reject').then(decision => {
          const optionId = decision === 'allow' ? allow ?? reject : reject;
          const outcome = optionId === undefined ? { outcome: 'cancelled' } : { outcome: 'selected', optionId };
          this.send({ id, result: { outcome } });
        });
      } else {
        this.send({ id, error: { code: -32601, message: 'Method not found' } });
      }
      return;
    }
    if (typeof id !== 'number') throw new Error('Missing response ID');
    const request = this.pending.get(id);
    if (!request) return;
    this.pending.delete(id);
    if (isObject(error)) {
      request.reject(Object.assign(new Error(String(error.message ?? 'ACP error')), {
        code: error.code, data: error.data,
      }));
    } else if (isObject(result)) {
      request.resolve(result);
    } else {
      request.reject(new Error('Invalid ACP response'));
    }
  }
}
