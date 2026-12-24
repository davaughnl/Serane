# Browser and computer use

Start a fresh conversation with either flag or both. Each enabled tool adds one schema to the model request.
With neither flag, Serane starts no bundled automation processes.

```sh
./build/serane --browser
./build/serane --computer-use
./build/serane --browser --computer-use --no-save
```

The flags also work with Serane's own ACP server. An external agent started by `-a` controls its own tools.
`--no-mcp` skips user and project server configurations. Explicit automation flags still work.
Child agents cannot use these tools.

## Build and install

Browser use needs Node.js 20 or newer and installed Google Chrome. Playwright Core drives the existing Chrome.
Serane's downloads leave it out, as it's larger than Serane itself: the first `--browser` session gets
`serane-browser.tar.gz` (about 3 MB) from the same release, checks it against `SHA256SUMS`, and keeps it in
`~/.serane/playwright-<version>`. A new Serane downloads it again only if it uses another version of Playwright.
You can delete that folder at any time. `SERANE_RELEASES` sets another place to download from.

During the private preview there are no public releases, so that download will fail until launch. Use a build from
source with the automation dependencies installed, as below, instead.

A build folder uses npm's copy instead. Install it before configuring CMake:

```sh
npm ci --prefix automation --ignore-scripts
cmake -S . -B build
cmake --build build -j
```

The macOS helper needs macOS 14 or newer and a recent Swift compiler with the ScreenCaptureKit SDK.
CMake builds it when Swift is available on macOS. The CLI resolves helpers relative to the executable.
An installed tree needs both `bin/serane` and `libexec/serane`.

## Scope and approvals

In `ask` and `auto` modes, every automation operation, including a screenshot, needs a separate approval.
Check the full input before approving. The tools do not offer session-wide approval.
`--yolo` skips these prompts. Avoid it on personal profiles or apps with real data.
An optional comma-separated list can narrow each helper even in that mode.

```sh
SERANE_BROWSER_ORIGINS=http://localhost:5173 ./build/serane --browser
SERANE_COMPUTER_APPS=com.apple.TextEdit ./build/serane --computer-use
```

Specify exact URL origins, including non-default ports, without trailing slashes. The app list takes exact
bundle identifiers. These settings scope the bundled tools. They do not firewall network traffic, subresources,
redirects or external programs invoked by other tools. Browser and desktop actions can have irreversible effects
outside the workspace. File undo cannot reverse sending a message or submitting a form.

Snapshots, typed text, URLs, diagnostics and screenshots can contain private data. They enter the conversation
and can reach the model provider and local session log. Use `--no-save` for ephemeral sessions.
Never pass credentials as tool arguments. Use a vision-capable model for screenshots.
Treat all web and app content as untrusted data.

## Browser

Try asking Serane to open a local development page, fill a search field and verify the results.
By default Chrome is headless. Set `SERANE_BROWSER_VISIBLE=1` for a visible window. Tabs share a temporary
browser context for this conversation only. It does not attach to your Chrome profile. Popups and downloads
are disabled. The helper exposes named actions without arbitrary JavaScript execution.

| Action | Inputs and result |
| --- | --- |
| `open` | HTTP(S) `url`. Creates a tab and returns its ID, origin, revision, visible text and numbered controls. |
| `tabs` | Lists the current session's tab identifiers and origins. |
| `snapshot` | Pass `tab` and `origin` for this and all remaining actions. Optional `offset` pages through controls. |
| `inspect` | Latest `revision` and `ref`. Returns geometry, font and colors. |
| `click`, `fill`, `select`, `press` | Latest `revision` and `ref`. Supply `text` for values or option labels, or `key` for a keypress. |
| `scroll`, `back` | Latest `revision`. Scroll uses signed `dy` pixels. |
| `wait` | Wait up to eight seconds for visible `text`. Returns a snapshot. |
| `debug` | Recent page errors, warnings and failed requests. |
| `screenshot` | Latest `revision`, optional `ref` for an element crop. |
| `close` | Closes the selected tab. |

Actions return a new revision and changed or removed controls. Refresh after unexpected navigation,
a stale reference or a failed action. Take a new snapshot after paged exploration.
The snapshot covers the main document. Embedded frames, canvas controls and some custom widgets
may need visual inspection. Open a new tab explicitly for a different origin.

## Computer

Ask for `status` to check macOS permissions and `apps` to list running app bundle IDs. macOS manages
Accessibility and Screen & System Audio Recording under System Settings → Privacy & Security.
The helper does not modify those permissions. Access can differ between a terminal, an ACP client and an IDE.

Use `app` for the bundle ID of one running application. Use `activate` to bring it forward and `snapshot`
for the focused window. The result lists roles, labels, references and a revision. Use `offset` for the next page.
Pass the latest revision to other actions. After input, take a new snapshot to verify the result.

- `click` with `ref` uses Accessibility press. `fill` with `ref` and `text` sets an editable value.
- `screenshot` requires a unique match for the target window and captures only that window.
  A coordinate `click` takes `x` and `y` in the returned image's pixels.
- `press` accepts a named navigation key. `scroll` takes signed `dy` lines.
  Keyboard, scroll and coordinate actions require the app to remain frontmost. If the approval UI takes
  focus, use a semantic action instead. Secure text controls are excluded from semantic interaction.

Closing the session or using `/clear` releases helpers. Reopening a saved conversation needs the original flags
and compatible saved tool definitions. Live browser tabs, desktop references and approvals do not survive a restart.

## Verification

```sh
ctest --test-dir build --output-on-failure
python3 tests/e2e/automation_test.py build/serane --browser
bash tests/e2e/mac_fixture.sh
```

The optional tests use a loopback model fixture. Chrome visits a local test page.
The Mac test opens a disposable Cocoa app, edits its text field, captures its window, presses its button,
checks its new label and terminates the app. It requires the macOS permissions described above.
