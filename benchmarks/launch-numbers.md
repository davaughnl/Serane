# Launch numbers

## Current build (plugins and `serane ssh`)

Measured 2026-12-24 on the same Apple M4 Pro, on battery. Serane was built from source (6c841c9 plus `serane ssh`) with the
release's settings and packed by `packaging/package.sh`; the previous build was rebuilt the same way, for comparison. All four
ran in one session, each launch with an empty home folder and an empty git folder. Serane had a placeholder API key, so it
opened its connection as it does in use.

| | serane, current | serane, previous build rebuilt | Claude Code 2.1.340 | Codex 0.178.0 |
|---|---|---|---|---|
| Binary on disk | **2.4 MB** (1.43 MB download) | 2.3 MB (1.35 MB download) | 310 MB | 294 MB |
| Idle interactive session, RSS | **11.3 MB** | 11.0 MB | 149 MB | 77 MB (main process) |
| First screen output after launch | **8.3 ms** | 8.7 ms | 60 ms | 333 ms |

- First output is the time to the first 200 bytes on a 120x40 `xterm-256color` terminal, launches interleaved: median of 25
  for serane and 15 for the others, after one warm-up launch each. RSS is the median of 3 sessions, after 8 s idle.
- The rebuilt previous build has the size and memory of the published one, but its first output took 8.7 ms here and ~19 ms in the
  table below. The measuring script was a different one, so compare times only within one table.

## Previous build

Measured 2026-12-23 on the same Apple M4 Pro, with the published macOS arm64 release. All three ran in one session with an
empty home folder and an empty git folder: time to the first 200 bytes on the terminal (median of 15, interleaved), and
RSS after 8 s idle.

| | serane, previous build | Claude Code 2.1.340 | Codex 0.178.0 |
|---|---|---|---|
| Binary on disk | **2.3 MB** (1.35 MB download) | 310 MB | 294 MB |
| Idle interactive session, RSS | **11.2 MB** | 149 MB | 77 MB (main process) |
| First screen output after launch | **~19 ms** | ~78 ms | ~291 ms |

- The build before that measured 8.7 MB idle. The other 2.5 MB is the connection the previous build opens before the first prompt: without it,
  it measured 8.9 MB.
- Those two builds take equally long to the first output (18.5 and 18.2 ms, 40 runs each, interleaved). The ~9 ms below
  was measured differently, so compare times only within one table.

## Earliest measured build

Measured 2026-12-17 on an Apple M4 Pro (24 GB), macOS 26.7.2, an early serane Release build
(`build/serane`, built from f967820). Other agents: the versions installed on the same machine
(Claude Code 2.1.340, Codex 0.178.0, opencode). Same idle conditions for all, an empty git folder.

## Head to head

| | serane | Claude Code | Codex | opencode |
|---|---|---|---|---|
| Binary on disk | **4.6 MB** (4.0 MB stripped) | 310 MB | 294 MB | 226 MB |
| Idle interactive session, RSS | **8.8 MB** | 154 MB | 74 MB | 189 MB |
| First screen output after launch | **~9 ms** | ~86 ms | ~270 ms | ~77 ms |
| `--version`, median of 30 | **3.2 ms** | 11.1 ms | 9.0 ms | 35.7 ms |

Video-ready ratios: about **65× smaller** than Claude Code on disk, **17× less memory** than Claude Code
(8× less than Codex, 21× less than opencode), and on screen about **9× faster** than Claude Code.

## serane alone

| Metric | Value | How |
|---|---|---|
| Binary, default build (pixel UI + exec/QuickJS) | 4.6 MB, **4.0 MB stripped**, 2.0 MB gzipped | `ls`, `strip`, `gzip -9` |
| Binary, lean build (`-DSERANE_EXEC=OFF -DSERANE_PIXEL_UI=OFF`) | **2.7 MB stripped** | separate build |
| Cold start, `--version` | **3.75 ms** median (p5 3.4, p95 4.2), 200 runs | `/usr/bin/true` takes 1.66 ms in the same harness, so serane's own work is ~2 ms |
| Peak memory, `--version` | 1.5 MB footprint, 6.0 MB RSS | `/usr/bin/time -l` |
| Idle interactive session | 8.8 MB RSS, 1 process | pty, sampled at 8 s, 3 runs |
| Dependencies | libcurl, zlib, libc++ (system) + macOS frameworks | `otool -L` |
| Source | ~27.7K lines of C++20 in `src/` | `wc -l` |
| Idle CPU while waiting on the model | 0% (no polling) | SPEC budget table |

## Capabilities (from README and SPEC)

- **Any model:** Anthropic, ChatGPT plan (`serane login`), OpenAI, xAI, Vercel AI Gateway, OpenCode, DeepSeek,
  Groq, plus any compatible or local server via `models.json`.
- **Drive other agents** with your own subscriptions over ACP: `-a claude`, `codex`, `gemini`, `grok`, `opencode`, `fx`.
  Also runs *as* an ACP agent in Zed and other ACP clients.
- **The harness tells the model what happened:** syntax checks after every edit (C/C++, Python, JSON, shell, JS,
  Go, Ruby, PHP), workspace change reports, stale-read warnings, a file watcher, parsed compiler/CMake/CTest output.
  Only failures cost tokens.
- **Tools:** search, read_file, write_file, edit_file, Codex-format apply_patch (all files or none), bash with
  long-running and tty processes, `exec` (QuickJS scripts that chain tools in one round trip), wake.
- **MCP client:** stdio + Streamable HTTP; one small `mcp` tool searches large tool catalogs instead of sending every definition.
- **Team mode:** an orchestrator that runs parallel child agents, each role on its own provider and model.
- **Browser and macOS computer use** (`--browser`, `--computer-use`).
- **Safety:** auto / ask / read / sudo approval modes, secrets and outside-folder paths always ask, `/undo` of every change.
- **Pixel interface** in Ghostty, kitty, WezTerm and Rex (kitty graphics protocol), text UI elsewhere.
- Saved and resumable conversations, project `AGENTS.md`, queued messages while it works.
- Roadmap: 93 items done, 71 to do (SPEC.md).

## Token benchmark (from the 2026-12-17 Codex comparison, run 3)

Same task, gpt-6.3-astra at medium effort: serane used **23 requests vs Codex 27**, cost **$1.56 vs $1.66**,
but took **~9.9 min vs ~7.9 min**. So "cheaper, fewer round trips" holds; "finishes first" does not yet.

## Startup breakdown (after the export fix)

`--version` takes **2.70 ms** (was 2.89 ms; interleaved, 400 runs each). Of that:

| Part | Time |
|---|---|
| macOS starting any process (empty C program) | 1.50 ms |
| Loading CoreFoundation, which system libcurl, FSEvents and CoreText all pull in | ~0.65 ms |
| dyld binding serane's ~430 imported symbols | ~0.5 ms |
| serane's own code up to exit | < 0.1 ms |

The executable no longer exports symbols (`-Wl,-exported_symbol,__mh_execute_header`): one exported weak symbol
had made dyld coalesce weak binds across every loaded image. Loading the libraries lazily would only help
`--version`, since every real path needs CoreFoundation; the linker's own lazy loading needs a macOS 27 target.

## Caveats

- This is a snapshot of the measured build, not a guarantee for later versions. Its default binary was 4.0 MB stripped
  (2.7 MB lean), and `--version` measured 3.75 ms here (3.2 ms in the 30-run comparison). The default build
  exceeded the SPEC's < 3 MB size budget.
- Claude Code and opencode bundle a JS runtime in their binaries, so part of the size gap is the runtime.
- "First screen output" is the time to the first 200 bytes on the terminal. It's comparable across agents but is
  not "ready to type".
- Peak memory during a long real session was not measured here; the interactive RSS figure describes an idle session.
