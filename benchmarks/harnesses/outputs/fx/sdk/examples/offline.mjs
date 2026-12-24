// Exercise the real SDK transport against a scripted ACP peer. No model or CLI needed.
import { fileURLToPath } from 'node:url';
import { createSerane } from 'libserane';

const agent = createSerane({
  binary: fileURLToPath(new URL('../test/fixtures/acp.mjs', import.meta.url)),
  provider: 'fixture', model: 'echo', env: { EXPECTED_CWD: process.cwd() },
  onPermission({ toolCall }) {
    console.log('Declining:', toolCall.title);
    return 'reject';
  },
});
try {
  const session = await agent.session();
  for (const prompt of ['Hello, Serane!', 'permission']) {
    for await (const event of session.prompt(prompt)) console.log(event);
  }
} finally {
  await agent.close();
}
