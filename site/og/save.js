// Saves og/ as public/og.png, with Vite and an installed Chrome (or $CHROME).
import { mkdtempSync, rmSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { fileURLToPath } from "node:url";
import { promisify } from "node:util";
import { execFile } from "node:child_process";
import { createServer } from "vite";

const root = fileURLToPath(new URL("..", import.meta.url));
const chrome = process.env.CHROME ||
  (process.platform === "darwin" ? "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome" : "google-chrome");
const server = await createServer({ root, server: { host: "127.0.0.1", port: 0 }, logLevel: "error" });
const profile = mkdtempSync(join(tmpdir(), "pikachu-og-"));
try {
  await server.listen();
  await promisify(execFile)(chrome, ["--headless=new", `--user-data-dir=${profile}`, "--no-first-run", "--hide-scrollbars",
    "--force-device-scale-factor=1", "--window-size=1200,630", "--virtual-time-budget=5000",
    `--screenshot=${join(root, "public/og.png")}`, `${server.resolvedUrls.local[0]}og/`], { timeout: 45_000 });
} finally {
  await server.close();
  rmSync(profile, { recursive: true, force: true, maxRetries: 5 });
}
