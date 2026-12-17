import assert from 'node:assert/strict';
import { request } from 'node:http';
import test from 'node:test';
import { startTools } from '../dist/tools.js';

const echo = {
  name: 'echo', description: 'Echo a message',
  inputSchema: { type: 'object', properties: { msg: { type: 'string' } } },
  execute: async ({ msg }) => `echo: ${msg}`,
};

async function setup(t, ...tools) {
  const adapter = await startTools(tools);
  t.after(() => adapter.close());
  return adapter;
}

function send(server, message, { headers, method = 'POST', path, chunked } = {}) {
  const body = typeof message === 'string' ? message : JSON.stringify(message);
  return new Promise((resolve, reject) => {
    const req = request(server.url, {
      method, path: path ?? new URL(server.url).pathname,
      headers: {
        'content-type': 'application/json',
        ...Object.fromEntries(server.headers.map(({ name, value }) => [name, value])),
        ...headers,
      },
    }, res => {
      let text = '';
      res.setEncoding('utf8').on('data', chunk => { text += chunk; });
      res.on('error', reject).on('end', () => resolve({ status: res.statusCode, text }));
    });
    req.on('error', reject);
    if (chunked) req.write(body);
    req.end(chunked ? undefined : body);
  });
}

async function rpc(server, method, params, id = 1) {
  const { status, text } = await send(server, { jsonrpc: '2.0', id, method, params });
  assert.equal(status, 200);
  const response = JSON.parse(text);
  assert.equal(response.jsonrpc, '2.0');
  assert.equal(response.id, id);
  return response;
}

test('Pikachu discovery, legacy initialization, listing and execution', async t => {
  const { server } = await setup(t, echo);
  assert.equal(server.name, 'app');
  assert.equal(server.type, 'http');
  assert.match(server.url, /^http:\/\/127\.0\.0\.1:\d+\/mcp$/);
  assert.deepEqual((await rpc(server, 'server/discover', {})).result.supportedVersions, ['2026-07-28']);
  const init = await rpc(server, 'initialize', { protocolVersion: '2025-11-25' });
  assert.equal(init.result.protocolVersion, '2025-11-25');
  assert.deepEqual(init.result.capabilities.tools, {});
  assert.deepEqual(await send(server, { jsonrpc: '2.0', method: 'notifications/initialized' }), { status: 202, text: '' });
  const { name, description, inputSchema } = echo;
  assert.deepEqual((await rpc(server, 'tools/list', {}, 0)).result.tools, [{ name, description, inputSchema }]);
  const call = await rpc(server, 'tools/call', { name, arguments: { msg: 'λ' } }, 'call');
  assert.deepEqual(call.result.content, [{ type: 'text', text: 'echo: λ' }]);
});

test('execution errors are MCP results, not transport failures', async t => {
  const { server } = await setup(t,
    { ...echo, execute() { throw new Error('not available'); } },
    { ...echo, name: 'async', async execute() { throw new Error('not available'); } });
  for (const name of ['echo', 'async']) {
    const { result } = await rpc(server, 'tools/call', { name });
    assert.deepEqual(result, { isError: true, content: [{ type: 'text', text: 'not available' }] });
  }
});

test('only authenticated loopback MCP POSTs can execute tools', async t => {
  let calls = 0;
  const { server } = await setup(t, { ...echo, execute: () => String(++calls) });
  const other = await setup(t, echo);
  const message = { jsonrpc: '2.0', id: 2, method: 'tools/call', params: { name: echo.name } };
  for (const [options, status] of [
    [{ headers: { Authorization: '' } }, 401],
    [{ headers: { Authorization: other.server.headers[0].value } }, 401],
    [{ headers: { Host: 'external.test' } }, 403],
    [{ headers: { Origin: 'https://external.test' } }, 403],
    [{ method: 'PUT' }, 405], [{ path: '/' }, 404],
    [{ headers: { 'content-type': 'text/plain' } }, 415],
  ]) assert.equal((await send(server, message, options)).status, status);
  assert.equal(calls, 0);
});

test('invalid requests, arguments and oversized bodies do not dispatch', async t => {
  let calls = 0;
  const { server } = await setup(t, { ...echo, execute: () => String(++calls) });
  for (const body of ['{', null, [], { jsonrpc: '2.0', id: {}, method: 'tools/list' }]) {
    const { status, text } = await send(server, body);
    assert.equal(status, 400);
    assert.equal(JSON.parse(text).error.code, body === '{' ? -32700 : -32600);
  }
  for (const chunked of [true, false]) {
    assert.equal((await send(server, ' '.repeat(1024 * 1024 + 1), { chunked })).status, 413);
  }
  assert.equal((await rpc(server, 'unknown')).error.code, -32601);
  for (const params of [null, [], {}, { name: 'toString' }, { name: 'echo', arguments: [] }, { name: 'echo', arguments: null }]) {
    assert.equal((await rpc(server, 'tools/call', params)).error.code, -32602);
  }
  await send(server, { jsonrpc: '2.0', method: 'tools/call', params: { name: 'echo' } });
  assert.equal(calls, 0);
  assert.equal((await rpc(server, 'tools/call', { name: 'echo' })).result.content[0].text, '1');
});

test('invalid registrations fail before listening', async () => {
  await assert.rejects(startTools([echo, echo]), /Duplicate/);
  await assert.rejects(startTools([{ ...echo, name: 'bad\r\nheader' }]), /Invalid/);
  await assert.rejects(startTools([{ ...echo, execute: null }]), /Invalid/);
});

test('close interrupts in-flight HTTP calls and is idempotent', { timeout: 3000 }, async t => {
  let started;
  const running = new Promise(resolve => { started = resolve; });
  const { server, close } = await setup(t, { ...echo, execute() {
    started();
    return new Promise(() => {});
  } });
  const pending = assert.rejects(rpc(server, 'tools/call', { name: 'echo' }), { code: 'ECONNRESET' });
  await running;
  await Promise.all([close(), close(), pending]);
  await assert.rejects(rpc(server, 'tools/list'), { code: 'ECONNREFUSED' });
});
