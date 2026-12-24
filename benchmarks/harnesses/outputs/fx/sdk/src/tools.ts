import { randomBytes, timingSafeEqual } from 'node:crypto';
import { createServer, type IncomingMessage, type ServerResponse } from 'node:http';

export type Tool = {
  name: string;
  description: string;
  inputSchema: Record<string, unknown>;
  execute: (input: Record<string, unknown>) => string | Promise<string>;
};

const maxBody = 1024 * 1024;
const info = { capabilities: { tools: {} }, serverInfo: { name: 'app', version: '1' } };

function isObject(value: unknown): value is Record<string, unknown> {
  return typeof value === 'object' && value !== null && !Array.isArray(value);
}

function json(res: ServerResponse, body: object, status = 200) {
  const data = JSON.stringify({ jsonrpc: '2.0', ...body });
  res.writeHead(status, { 'Content-Type': 'application/json' }).end(data);
}

async function dispatch(res: ServerResponse, msg: unknown, tools: Map<string, Tool>) {
  if (!isObject(msg) || msg.jsonrpc !== '2.0' || typeof msg.method !== 'string' ||
      (msg.id !== undefined && typeof msg.id !== 'string' && !Number.isSafeInteger(msg.id))) {
    return json(res, { id: null, error: { code: -32600, message: 'Invalid request' } }, 400);
  }
  const { id, method, params = {} } = msg;
  // Notifications never trigger application code, even if named tools/call.
  if (id === undefined) {
    res.writeHead(202).end();
    return;
  }
  const reply = (result: unknown) => json(res, { id, result });
  const error = (code: number, message: string) => json(res, { id, error: { code, message } });
  if (!isObject(params)) return error(-32602, 'Invalid params');

  switch (method) {
    case 'server/discover':
      return reply({ ...info, supportedVersions: ['2026-07-28'] });
    case 'initialize':
      return reply({ ...info, protocolVersion: '2025-11-25' });
    case 'ping':
      return reply({});
    case 'tools/list':
      return reply({ tools: Array.from(tools.values(), ({ name, description, inputSchema }) =>
        ({ name, description, inputSchema })) });
    case 'tools/call': {
      const { name, arguments: input = {} } = params;
      if (typeof name !== 'string' || !isObject(input)) return error(-32602, 'Invalid tool arguments');
      const tool = tools.get(name);
      if (!tool) return error(-32602, 'Unknown tool');
      try {
        const text = await tool.execute(input);
        if (typeof text !== 'string') throw new TypeError('Tool must return a string');
        return reply({ content: [{ type: 'text', text }] });
      } catch (e) {
        const text = e instanceof Error ? e.message : 'Tool execution failed';
        return reply({ isError: true, content: [{ type: 'text', text }] });
      }
    }
    default:
      return error(-32601, 'Method not found');
  }
}

export async function startTools(tools: Tool[]) {
  const registry = new Map<string, Tool>();
  for (const tool of tools) {
    if (typeof tool?.name !== 'string' || !/^[\w.-]{1,128}$/.test(tool.name) ||
        typeof tool.description !== 'string' || !isObject(tool.inputSchema) || typeof tool.execute !== 'function') {
      throw new TypeError('Invalid application tool');
    }
    if (registry.has(tool.name)) throw new TypeError(`Duplicate tool: ${tool.name}`);
    registry.set(tool.name, tool);
  }

  const authorization = `Bearer ${randomBytes(32).toString('hex')}`;
  const expected = Buffer.from(authorization);
  let closing: Promise<void> | undefined;
  async function handle(req: IncomingMessage, res: ServerResponse) {
    const reject = (status: number) => { res.writeHead(status, { Connection: 'close' }).end(); };
    if (req.headers.host !== `127.0.0.1:${req.socket.localPort}` || req.headers.origin !== undefined) return reject(403);
    if (req.url !== '/mcp') return reject(404);
    if (req.method !== 'POST') return reject(405);
    const token = Buffer.from(req.headers.authorization ?? '');
    if (token.length !== expected.length || !timingSafeEqual(token, expected)) return reject(401);
    if (!/^application\/json\s*(;|$)/i.test(req.headers['content-type'] ?? '')) return reject(415);
    // Drain excess data without buffering it. Destroying the socket while the
    // client is still uploading can reset the connection before it sees 413.
    const tooLarge = () => {
      req.resume();
      res.writeHead(413).end();
    };
    if (Number(req.headers['content-length']) > maxBody) return tooLarge();

    const chunks: Buffer[] = [];
    let size = 0;
    for await (const chunk of req.iterator({ destroyOnReturn: false })) {
      size += chunk.length;
      if (size > maxBody) return tooLarge();
      chunks.push(chunk);
    }
    if (closing || res.destroyed) return;
    let message: unknown;
    try {
      message = JSON.parse(new TextDecoder('utf-8', { fatal: true }).decode(Buffer.concat(chunks)));
    } catch {
      return json(res, { id: null, error: { code: -32700, message: 'Parse error' } }, 400);
    }
    await dispatch(res, message, registry);
  }

  const http = createServer({ requestTimeout: 30_000 }, (req, res) => {
    handle(req, res).catch(() => {
      if (!res.destroyed && !res.headersSent) res.writeHead(500).end();
    });
  });
  await new Promise<void>((resolve, reject) => {
    http.once('error', reject);
    http.listen(0, '127.0.0.1', () => {
      http.off('error', reject);
      resolve();
    });
  });
  const address = http.address();
  if (!address || typeof address === 'string') throw new Error('Missing tool server address');
  return {
    server: {
      name: 'app', type: 'http' as const, url: `http://127.0.0.1:${address.port}/mcp`,
      headers: [{ name: 'Authorization', value: authorization }],
    },
    close() {
      return closing ??= new Promise<void>((resolve) => {
        http.close(() => resolve());
        // A disconnected agent or hung application tool must not stall shutdown.
        http.closeAllConnections();
      });
    },
  };
}
