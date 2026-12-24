import { readFileSync, existsSync } from "node:fs";
import test from "node:test";
import assert from "node:assert/strict";
import { pages } from "./pages.js";

test("built page and its assets exist", () => {
  const html = readFileSync("dist/index.html", "utf8");
  assert.ok(html.includes('id="root"'));
  for (const [, url] of html.matchAll(/(?:href|src)="([^"]+)"/g)) {
    if (!url.startsWith("https://")) assert.ok(existsSync("dist/" + url.replace(/^\//, "")), url);
  }
});
test("links to the site have a preview image", () => {
  const html = readFileSync("dist/index.html", "utf8");
  const tag = name => html.match(new RegExp(`<meta (?:property|name)="${name}" content="([^"]+)"`))?.[1];
  assert.equal(tag("twitter:card"), "summary_large_image");
  assert.equal(tag("twitter:image"), tag("og:image"));
  const image = readFileSync("dist" + new URL(tag("og:image")).pathname);
  assert.equal(image.toString("latin1", 1, 4), "PNG");
  assert.deepEqual([image.readUInt32BE(16), image.readUInt32BE(20)].map(String), [tag("og:image:width"), tag("og:image:height")]);
});
test("in-page links resolve and heading IDs are unique", () => {
  const slug = s => s.toLowerCase().replace(/[^a-z0-9]+/g, "-");
  const ids = pages.flatMap(([, id, , , ...sections]) => [id, ...sections.map(([name]) => `${id}-${slug(name)}`)]);
  assert.equal(new Set(ids).size, ids.length);
  for (const [, , , , ...sections] of pages) {
    for (const [, ...blocks] of sections) {
      for (const block of blocks) {
        if (typeof block !== "string") continue;
        for (const [, target] of block.matchAll(/\[[^\]]+\]\((\w+)\)/g)) assert.ok(ids.includes(target), target);
      }
    }
  }
});
