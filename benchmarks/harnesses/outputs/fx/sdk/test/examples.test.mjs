import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { once } from 'node:events';
import { mkdtempSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, resolve } from 'node:path';
import { test } from 'node:test';
import { fileURLToPath } from 'node:url';
import { provider } from './fixtures/provider.mjs';

async function run(t, file, steps) {
  const home = mkdtempSync(join(tmpdir(), 'pikachu-example-'));
  t.after(() => rmSync(home, { recursive: true, force: true }));
  const cwd = mkdtempSync(join(home, 'project-'));
  const args = [fileURLToPath(new URL(`../examples/${file}`, import.meta.url))];
  if (file.endsWith('.ts')) args.unshift('--experimental-strip-types');
  const env = { ...process.env, HOME: home };
  let requests;
  if (steps) {
    const fixture = await provider(t, steps);
    requests = fixture.requests;
    Object.assign(env, fixture.env, {
      PIKACHU_PROVIDER: 'anthropic', PIKACHU_MODEL: 'claude-sonnet-4-6',
      PIKACHU_BIN: resolve(process.env.PIKACHU_BIN),
    });
  }
  const child = spawn(process.execPath, args, { cwd, env, timeout: 15_000 });
  let output = '';
  let diagnostics = '';
  child.stdout.on('data', chunk => output += chunk);
  child.stderr.on('data', chunk => {
    diagnostics += chunk;
    if (diagnostics.includes('Allow once?') && !child.stdin.writableEnded) child.stdin.end('y\n');
  });
  const [code] = await once(child, 'close');
  assert.equal(code, 0, diagnostics);
  return { output, requests };
}

test('offline example runs without credentials or a native binary', async t => {
  const { output } = await run(t, 'offline.mjs');
  assert.match(output, /Hello, Pikachu!/);
  assert.match(output, /Declining: Write notes/);
});

const native = { skip: !process.env.PIKACHU_BIN };
test('stream.ts works against a local provider', {
  skip: native.skip || !process.allowedNodeEnvironmentFlags.has('--experimental-strip-types'),
}, async t => {
  const { output } = await run(t, 'stream.ts', ['sample text']);
  assert.equal(output, 'sample text');
});

test('tools.mjs approves a call and continues the session', native, async t => {
  const { output, requests } = await run(t, 'tools.mjs', [
    { name: 'mcp', input: { action: 'call', tool: 'mcp__app__build_label', input: {} } },
    'The label is preview-42.', 'preview-42',
  ]);
  assert.match(JSON.stringify(requests[1].messages.at(-1)), /preview-42/);
  assert.equal(output, 'The label is preview-42.\npreview-42\n');
});
