# Contributing to SERANE

SERANE is a tiny, fast, token-efficient coding agent for your terminal,
written in C++20. It is currently in private preview; contributions are
welcome from people with repository access.

## Build and test

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure -j 3
git diff --check
```

There is no separate project-wide lint target. Please make sure the
build succeeds, the tests pass, and `git diff --check` is clean before
opening a pull request. Smoke-check the result:

```sh
./build/serane --version
./build/serane --help
./build/serane -s openai   # provider selection
```

## House rules

- Use extendable and scalable architecture.
- Ask before keeping backward compatibility; it is mostly not needed.
  SERANE prefers clean breaks over legacy aliases.
- No new file should be larger than 700 lines. Files older than
  `AGENTS.md` are exceptions.
- Stay small and fast: no new dependencies or bloat without a clear
  win, and no features removed to make a change easier.
- Brand is **SERANE** in headings and UI, **Serane** in prose, and the
  command is lowercase `serane`. Provider selection is `-s` (long form
  `--provider`). Configuration lives in `~/.serane` and environment
  variables use the `SERANE_` prefix.

## Pull requests

- Keep changes focused; explain what changed and how you verified it
  (build, tests, binary size if it moved).
- Update the README, docs, or site in the same change when behavior or
  flags change. Docs must only claim what actually works today.
- Do not commit API keys, tokens, or private data. Benchmark logs and
  session files can contain model-visible content; check before adding
  them.

## Reporting bugs and ideas

Use the issue templates. For security issues, follow
[SECURITY.md](SECURITY.md) instead of opening a public issue.

## License

By contributing, you agree your contributions are licensed under the
Apache License, Version 2.0, the same license as the project.
