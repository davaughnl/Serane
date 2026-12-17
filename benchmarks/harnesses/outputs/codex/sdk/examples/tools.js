import { serveTools } from 'libpikachu'

await serveTools({
  lookup: {
    description: 'Look up a release by its tag',
    inputSchema: { type: 'object', properties: { tag: { type: 'string' } }, required: ['tag'] },
    run({ tag }) {
      if (typeof tag !== 'string') throw new TypeError('Expected a tag')
      return tag === 'v1' ? 'Released on Friday' : 'Unknown release'
    }
  }
})
