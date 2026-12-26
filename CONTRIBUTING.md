# Contributing to Serane

Serane is a tiny, fast, token-efficient coding agent for the terminal, written in C++20. Contributions are welcome.

## Build and test

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure -j 3
git diff --check
```

Before opening a pull request, make sure the build succeeds, the tests pass and `git diff --check` is clean (there is no
separate project-wide lint target). Then smoke-check the result:

```sh
./build/serane --version
./build/serane --help
./build/serane -s openai   # provider selection
```

## House rules

- Keep the architecture extendable and scalable.
- Ask before keeping backward compatibility. Serane prefers clean breaks to legacy aliases.
- No new file may exceed 700 lines. Files older than `AGENTS.md` are exempt.
- Stay small and fast: no new dependencies or bloat without a clear win, and no removing features to make a change easier.
- Write **Serane** in headings, UI and prose, and `serane` for the command. `-s` (long form `--provider`) selects the
  provider. Configuration lives in `~/.serane`, and environment variables start with `SERANE_`.

## Pull requests

- Keep changes focused. Say what changed and how you verified it (build, tests, and binary size if it moved).
- When behavior or flags change, update the README, docs or site in the same change. Docs may only claim what works today.
- Don't commit API keys, tokens or private data. Benchmark logs and session files can hold model-visible content, so check
  them before adding them.

## Bugs and ideas

Use the issue templates. For security issues, follow [SECURITY.md](SECURITY.md) instead of opening a public issue.

## License

Contributions are licensed under the project's license, the Apache License, Version 2.0.
