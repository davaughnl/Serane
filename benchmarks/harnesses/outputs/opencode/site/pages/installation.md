# Installation

Build Pikachu from this repository on macOS or Linux. The CLI runs independently of Node.js.

## Requirements

Install Git, CMake 3.20 or newer, a C++20 compiler, and libcurl development headers. On macOS use the Xcode command line tools and CMake. On Debian or Ubuntu:

```bash
sudo apt install git cmake build-essential libcurl4-openssl-dev
```

## Build from source

From the repository root:

```bash
cmake -S . -B build
cmake --build build --target pikachu -j 4
export PATH="$PWD/build:$PATH"
pikachu --version
```

The default build fetches QuickJS for the `exec` tool. To skip that download, add `-DPIKACHU_EXEC=OFF` to the first command. On macOS, a sibling AXTUI checkout enables the pixel interface. Otherwise Pikachu uses the text interface.

The PATH change lasts for this shell. For a persistent installation, build all targets, run `cmake --install build --prefix ~/.local --strip`, and add `~/.local/bin` to your shell's PATH.

## First prompt

[Set up a provider](/docs/providers), then start in a trusted project. For example, with `OPENAI_API_KEY` already set:

```bash
pikachu -p openai --approvals ask "What does this project do?"
```

For a key-free local exercise, try the [Node.js demo](/docs/library#offline-demo).
