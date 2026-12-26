# Browser and computer use

Start a fresh conversation with either or both flags. Each enabled tool adds one schema to the model request. With neither,
Serane starts no bundled automation processes.

```sh
./build/serane --browser
./build/serane --computer-use
./build/serane --browser --computer-use --no-save
```

The flags also work with Serane's own ACP server, while an external agent started with `-a` controls its own tools.
`--no-mcp` skips user and project server configurations, but explicit automation flags still work. Child agents can't use
these tools.

## Build and install

Browser use needs Node.js 20 or newer and an installed Google Chrome, which Playwright Core drives. Serane's downloads leave
Playwright out, as it's larger than Serane: the first `--browser` session gets `serane-browser.tar.gz` (about 3 MB) from the
same release, checks it against `SHA256SUMS` and keeps it in `~/.serane/playwright-<version>`, which you can delete at any
time. A new Serane downloads it again only if it uses another Playwright version. `SERANE_RELEASES` sets another place to
download from.

A build folder uses npm's copy instead, installed before configuring CMake:

```sh
npm ci --prefix automation --ignore-scripts
cmake -S . -B build
cmake --build build -j
```

The macOS helper needs macOS 14 or newer and a recent Swift compiler with the ScreenCaptureKit SDK; CMake builds it when
Swift is available on macOS. The CLI finds helpers relative to the executable, so an installed tree needs both `bin/serane`
and `libexec/serane`.

## Scope and approvals

In `auto`, `ask` and `read` modes, every automation operation, screenshots included, needs its own approval, with no
session-wide option. Check the full input before approving. `--sudo` skips these prompts; avoid it on personal profiles or
apps with real data. An optional comma-separated list narrows each helper, even in that mode:

```sh
SERANE_BROWSER_ORIGINS=http://localhost:5173 ./build/serane --browser
SERANE_COMPUTER_APPS=com.apple.TextEdit ./build/serane --computer-use
```

Give exact URL origins, including non-default ports, without trailing slashes, and exact bundle identifiers for apps. These
settings scope the bundled tools only. They don't firewall network traffic, subresources, redirects or programs that other
tools invoke. Browser and desktop actions can have irreversible effects outside the workspace: file undo can't unsend a
message or a submitted form.

Snapshots, typed text, URLs, diagnostics and screenshots can contain private data. They enter the conversation and can reach
the model provider and local session log, so use `--no-save` for ephemeral sessions. Never pass credentials as tool
arguments. Use a vision-capable model for screenshots, and treat all web and app content as untrusted data.

## Browser

Try asking Serane to open a local development page, fill a search field and verify the results. Chrome is headless unless
`SERANE_BROWSER_VISIBLE=1`. Tabs share a temporary browser context for this conversation only, never your Chrome profile.
Popups and downloads are disabled. The helper exposes named actions, not arbitrary JavaScript.

| Action | Inputs and result |
| --- | --- |
| `open` | HTTP(S) `url`. Creates a tab and returns its ID, origin, revision, visible text and numbered controls. |
| `tabs` | Lists the current session's tab identifiers and origins. |
| `snapshot` | Pass `tab` and `origin` for this and all remaining actions. Optional `offset` pages through controls. |
| `inspect` | Latest `revision` and `ref`. Returns geometry, font and colors. |
| `click`, `fill`, `select`, `press` | Latest `revision` and `ref`. Supply `text` for values or option labels, or `key` for a keypress. |
| `scroll`, `back` | Latest `revision`. Scroll uses signed `dy` pixels. |
| `wait` | Waits up to eight seconds for visible `text` and returns a snapshot. |
| `debug` | Recent page errors, warnings and failed requests. |
| `screenshot` | Latest `revision`, optional `ref` for an element crop. |
| `close` | Closes the selected tab. |

Actions return a new revision and the changed or removed controls. Take a new snapshot after unexpected navigation, a stale
reference, a failed action or paged exploration. The snapshot covers the main document, so embedded frames, canvas controls
and some custom widgets may need visual inspection. Open a new tab explicitly for a different origin.

## Computer

Ask for `status` to check macOS permissions and `apps` to list running app bundle IDs. macOS manages Accessibility and Screen
& System Audio Recording under System Settings → Privacy & Security; the helper doesn't change them. Access can differ
between a terminal, an ACP client and an IDE.

Use `app` with the bundle ID of one running application, `activate` to bring it forward and `snapshot` for the focused
window, which lists roles, labels, references and a revision (`offset` gets the next page). Pass the latest revision to other
actions, and after input take a new snapshot to verify the result.

- `click` with `ref` uses Accessibility press. `fill` with `ref` and `text` sets an editable value.
- `screenshot` needs a unique match for the target window and captures only that window. A coordinate `click` takes `x` and
  `y` in the returned image's pixels.
- `press` accepts a named navigation key, and `scroll` takes signed `dy` lines. Keyboard, scroll and coordinate actions need
  the app to stay frontmost; if the approval UI takes focus, use a semantic action instead. Secure text controls are excluded
  from semantic interaction.

Closing the session or using `/clear` releases the helpers. Reopening a saved conversation needs the original flags and
compatible saved tool definitions. Live browser tabs, desktop references and approvals don't survive a restart.

## Verification

```sh
ctest --test-dir build --output-on-failure
python3 tests/e2e/automation_test.py build/serane --browser
bash tests/e2e/mac_fixture.sh
```

The optional tests use a loopback model fixture, and Chrome visits a local test page. The Mac test opens a disposable Cocoa
app, edits its text field, captures its window, presses its button, checks the new label and terminates the app. It needs the
macOS permissions above.
