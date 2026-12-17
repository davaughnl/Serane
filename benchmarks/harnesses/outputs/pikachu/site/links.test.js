import { readFileSync, existsSync } from "node:fs";
import test from "node:test";
import assert from "node:assert/strict";
import { pages } from "./pages.js";

const files = ["index.html", ...pages.map(([, id]) => id + ".html")];
for (const file of files) {
  test(file, () => {
    const html = readFileSync("dist/" + file, "utf8");
    assert.equal(html.match(/<h1>/g)?.length, 1);
    for (const [, url] of html.matchAll(/(?:href|src)="([^"]+)"/g)) {
      if (url.startsWith("#")) assert.ok(html.includes('id="' + url.slice(1) + '"'), url);
      else if (url.endsWith(".html")) assert.ok(files.includes(url), url);
      else assert.ok(existsSync("dist/" + url), url);
    }
  });
}
