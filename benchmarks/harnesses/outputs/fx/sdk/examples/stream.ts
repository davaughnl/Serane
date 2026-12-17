import { createPikachu, type PromptEvent } from 'libpikachu';

function display(event: PromptEvent) {
  switch (event.type) {
    case 'text_delta': process.stdout.write(event.delta); break;
    case 'tool_call': console.error(event.toolCallId, event.title); break;
    case 'tool_update': console.error(event.toolCallId, event.status); break;
    case 'done': console.error('\nStopped:', event.stopReason); break;
  }
}

const agent = createPikachu({
  binary: process.env.PIKACHU_BIN,
  provider: process.env.PIKACHU_PROVIDER ?? 'openai',
  model: process.env.PIKACHU_MODEL ?? 'gpt-6.2-sol',
});
try {
  const session = await agent.session();
  const cancel = () => session.cancel();
  process.once('SIGINT', cancel);
  try {
    const question = process.argv.slice(2).join(' ') || 'Explain this project in two sentences.';
    for await (const event of session.prompt(question)) display(event);
  } finally {
    process.off('SIGINT', cancel);
  }
} finally {
  await agent.close();
}
