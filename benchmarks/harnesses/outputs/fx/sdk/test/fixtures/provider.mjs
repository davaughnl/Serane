import { once } from 'node:events';
import { createServer } from 'node:http';

// One Anthropic Messages SSE response per turn, including streamed tool input.
function stream(response, step) {
  response.writeHead(200, { 'content-type': 'text/event-stream' });
  function event(type, payload = {}) {
    response.write(`event: ${type}\ndata: ${JSON.stringify({ type, ...payload })}\n\n`);
  }
  const text = typeof step === 'string';
  const content_block = text ? { type: 'text', text: '' } : { type: 'tool_use', id: 'call1', name: step.name, input: {} };
  const delta = text ? { type: 'text_delta', text: step } : { type: 'input_json_delta', partial_json: JSON.stringify(step.input) };
  event('message_start', { message: { usage: { input_tokens: 1 } } });
  event('content_block_start', { index: 0, content_block });
  event('content_block_delta', { index: 0, delta });
  event('content_block_stop', { index: 0 });
  event('message_delta', { delta: { stop_reason: text ? 'end_turn' : 'tool_use' }, usage: { output_tokens: 1 } });
  event('message_stop');
  response.end();
}

export async function provider(t, steps) {
  const requests = [];
  const server = createServer(async (req, res) => {
    if (req.method === 'GET') {
      res.writeHead(200, { 'content-type': 'application/json' }).end('{"data":[]}');
      return;
    }
    if (req.method !== 'POST' || req.url.split('?')[0] !== '/v1/messages') {
      res.writeHead(404).end();
      return;
    }
    let body = '';
    req.setEncoding('utf8');
    for await (const chunk of req) body += chunk;
    requests.push(JSON.parse(body));
    stream(res, steps[requests.length - 1] ?? 'unexpected request');
  });
  server.listen(0, '127.0.0.1');
  await once(server, 'listening');
  t.after(() => {
    server.close();
    server.closeAllConnections();
  });
  return { requests, env: {
    ANTHROPIC_API_KEY: 'test-only',
    ANTHROPIC_BASE_URL: `http://127.0.0.1:${server.address().port}`,
    NO_PROXY: '127.0.0.1', no_proxy: '127.0.0.1',
  } };
}
