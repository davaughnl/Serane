# Pikachu site

Open `index.html` directly in a modern browser, or from the repository root run `python3 -m http.server 8080 --bind 127.0.0.1 --directory site` and visit `http://127.0.0.1:8080/`. There is no build step, backend, analytics or remote asset dependency. The examples are documentation, not a live agent.

`guides.js` defines the page order, guide text and shared snippets. `site.js` renders the landing page, docs, navigation and search. Hash links such as `index.html#library` and `index.html#permissions/review-a-request` work without a routing server.

Optional browser smoke test (Node.js, npm and installed Google Chrome):

```sh
tools=$(mktemp -d)
npm install --prefix "$tools" playwright-core@1.66.0
NODE_PATH="$tools/node_modules" node site/check.cjs
```

Set `SCREEN_DIR` to an existing folder to capture desktop and mobile screenshots during the test.
