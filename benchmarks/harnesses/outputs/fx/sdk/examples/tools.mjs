import { createInterface } from 'node:readline/promises';
import { createPikachu } from 'libpikachu';

const ui = createInterface({ input: process.stdin, output: process.stderr });
const agent = createPikachu({
  binary: process.env.PIKACHU_BIN,
  provider: process.env.PIKACHU_PROVIDER ?? 'openai',
  model: process.env.PIKACHU_MODEL ?? 'gpt-6.2-sol',
  tools: [{
    name: 'build_label',
    description: 'Return the public build label for this application',
    inputSchema: { type: 'object', properties: {}, additionalProperties: false },
    execute(input) {
      if (Object.keys(input).length) throw new Error('No arguments expected');
      return 'preview-42';
    },
  }],
  async onPermission({ toolCall }) {
    console.error(JSON.stringify(toolCall, null, 2));
    return await ui.question('Allow once? [y/N] ') === 'y' ? 'allow' : 'reject';
  },
});
try {
  const session = await agent.session();
  for (const question of ['Use the app MCP tool build_label to get the build label.', 'Repeat just the label.']) {
    for await (const event of session.prompt(question)) {
      if (event.type === 'text_delta') process.stdout.write(event.delta);
      if (event.type === 'tool_update') console.error(event.toolCallId, event.status);
    }
    console.log();
  }
} finally {
  ui.close();
  await agent.close();
}
