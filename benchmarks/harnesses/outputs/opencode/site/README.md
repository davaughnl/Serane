# Pikachu site

From the repository root with Node.js 20+:

```sh
npm ci --prefix site
npm run dev --prefix site
```

Open the local URL printed by Vite. The site is independent of the engine and uses bundled fonts, SVGs, and Markdown. Documentation lives in `pages/`; add each page ID to `groups` in `main.js` to include it in navigation and local search.

`npm run build --prefix site` creates a local production build in `site/dist`. The site uses client-side routing; direct `/docs/*` requests need an `index.html` fallback, provided by Vite.

`npm test --prefix site` starts a temporary Vite server and checks routes, responsive layout, search, navigation, clipboard, and theme persistence in headless Chrome. Install Chrome locally or set `CHROME_BIN` to a Chromium executable.
