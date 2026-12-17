# Launch numbers

Measured 2026-12-17 on an Apple M4 Pro (24 GB), macOS 26.7.2, pikachu 0.1.0 Release build
(`build/pikachu`, built from f967820). Other agents: the versions installed on the same machine
(Claude Code 2.1.340, Codex 0.178.0, opencode). Same idle conditions for all, an empty git folder.

## Head to head

| | pikachu | Claude Code | Codex | opencode |
|---|---|---|---|---|
| Binary on disk | **4.6 MB** (4.0 MB stripped) | 310 MB | 294 MB | 226 MB |
| Idle interactive session, RSS | **8.8 MB** | 154 MB | 74 MB | 189 MB |
| First screen output after launch | **~9 ms** | ~86 ms | ~270 ms | ~77 ms |
| `--version`, median of 30 | **3.2 ms** | 11.1 ms | 9.0 ms | 35.7 ms |

Video-ready ratios: about **65× smaller** than Claude Code on disk, **17× less memory** than Claude Code
(8× less than Codex, 21× less than opencode), and on screen about **9× faster** than Claude Code.

## pikachu alone

| Metric | Value | How |
|---|---|---|
| Binary, default build (pixel UI + exec/QuickJS) | 4.6 MB, **4.0 MB stripped**, 2.0 MB gzipped | `ls`, `strip`, `gzip -9` |
| Binary, lean build (`-DPIKACHU_EXEC=OFF -DPIKACHU_PIXEL_UI=OFF`) | **2.7 MB stripped** | separate build |
| Cold start, `--version` | **3.75 ms** median (p5 3.4, p95 4.2), 200 runs | `/usr/bin/true` takes 1.66 ms in the same harness, so pikachu's own work is ~2 ms |
| Peak memory, `--version` | 1.5 MB footprint, 6.0 MB RSS | `/usr/bin/time -l` |
| Idle interactive session | 8.8 MB RSS, 1 process | pty, sampled at 8 s, 3 runs |
| Dependencies | libcurl, zlib, libc++ (system) + macOS frameworks | `otool -L` |
| Source | ~27.7K lines of C++20 in `src/` | `wc -l` |
| Idle CPU while waiting on the model | 0% (no polling) | SPEC budget table |

## Capabilities (from README and SPEC)

- **Any model:** Anthropic, ChatGPT plan (`pikachu login`), OpenAI, xAI, Vercel AI Gateway, OpenCode, DeepSeek,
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
- **Safety:** ask / auto / yolo approval modes, secrets and outside-folder paths always ask, `/undo` of every change.
- **Pixel interface** in Ghostty, kitty, WezTerm and Rex (kitty graphics protocol), text UI elsewhere.
- Saved and resumable conversations, project `AGENTS.md`, queued messages while it works.
- Roadmap: 93 items done, 71 to do (SPEC.md).

## Token benchmark (from the 2026-12-17 Codex comparison, run 3)

Same task, gpt-6.3-astra at medium effort: pikachu used **23 requests vs Codex 27**, cost **$1.56 vs $1.66**,
but took **~9.9 min vs ~7.9 min**. So "cheaper, fewer round trips" holds; "finishes first" does not yet.

## Startup breakdown (after the export fix)

`--version` takes **2.70 ms** (was 2.89 ms; interleaved, 400 runs each). Of that:

| Part | Time |
|---|---|
| macOS starting any process (empty C program) | 1.50 ms |
| Loading CoreFoundation, which system libcurl, FSEvents and CoreText all pull in | ~0.65 ms |
| dyld binding pikachu's ~430 imported symbols | ~0.5 ms |
| pikachu's own code up to exit | < 0.1 ms |

The executable no longer exports symbols (`-Wl,-exported_symbol,__mh_execute_header`): one exported weak symbol
had made dyld coalesce weak binds across every loaded image. Loading the libraries lazily would only help
`--version`, since every real path needs CoreFoundation; the linker's own lazy loading needs a macOS 27 target.

## Caveats

- The README's "2.6 MB" and "2.4 ms" are out of date for the default build: it is 4.0 MB stripped (2.7 MB lean),
  and `--version` measured 3.75 ms here (3.2 ms in the 30-run comparison). Both still beat the SPEC's < 5 ms
  start budget; the default build is over its < 3 MB size budget.
- Claude Code and opencode bundle a JS runtime in their binaries, so part of the size gap is the runtime.
- "First screen output" is the time to the first 200 bytes on the terminal. It's comparable across agents but is
  not "ready to type".
- Peak memory during a long real session wasn't measured here; the README cites ~8.5 MB RSS for a full tool loop.
