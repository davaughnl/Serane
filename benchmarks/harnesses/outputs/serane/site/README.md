# Local website

Use Node 20+, npm and Python 3. From the repo root:

```sh
npm ci --prefix site
npm start --prefix site
```

Open http://127.0.0.1:4173. `npm run build --prefix site` alone generates
static pages in `site/dist` with local fonts, illustration and search.
Edit `pages.js` for docs content and rebuild after changes. No API keys,
agent process or remote services needed. Run `npm test --prefix site` to
build and check page links, section anchors and static assets.
