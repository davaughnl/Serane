# Serane documentation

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
section of `pages.js`. Serane Sans (text) and Serane Mono (code and labels), both OFL, live in `fonts/`.

`public/og.png` is the image shown with links to the site on X, Slack and others. After changing `og/`, the
headline or the logo, run `npm run og --prefix site` to save it again (needs Chrome).
