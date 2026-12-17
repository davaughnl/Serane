# Pikachu documentation

A React documentation site built with Vite. Requires Node.js 20.19+ or 22.12+.

From the repository root:

```sh
npm ci --prefix site
npm run dev --prefix site
```

Open the URL printed by Vite. Edit `pages.js` for documentation content and
`src/` for React components. Styles live in `style.css`.

```sh
npm run build --prefix site
npm run preview --prefix site
npm test --prefix site
```

The production build is written to `site/dist`: one page that holds every
section of `pages.js`. Govi Sans (text) and Govi Mono (code and labels), both OFL, live in `fonts/`.
