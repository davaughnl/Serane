# Third-party software

Pikachu itself is under the [MIT License](LICENSE). The binary also contains, or is built with, the following.

| Component | Used for | License | Source |
|---|---|---|---|
| QuickJS (quickjs-ng) v0.18.0 | the `exec` tool's JavaScript engine, compiled into the binary (`-DPIKACHU_EXEC=OFF` leaves it out) | MIT | https://github.com/quickjs-ng/quickjs |
| AXTUI | the pixel interface on macOS, compiled into the binary (`-DPIKACHU_PIXEL_UI=OFF` leaves it out) | MIT | https://github.com/govijr/TUITron |
| libcurl | HTTP, linked from the system | curl (MIT-style) | https://curl.se |
| zlib | used by AXTUI, linked from the system | zlib | https://zlib.net |
| playwright-core 1.66.0 | optional browser control (`automation/`), installed with npm, not part of the binary | Apache-2.0 | https://github.com/microsoft/playwright |

QuickJS's notice: Copyright (c) 2017-2026 Fabrice Bellard, Copyright (c) 2017-2024 Charlie Gordon,
Copyright (c) 2023-2026 Ben Noordhuis, Copyright (c) 2023-2026 Saúl Ibarra Corretgé. Licensed under the MIT
License; the full text is in the QuickJS source.

Files under `benchmarks/harnesses/outputs/` were written by the benchmarked agents; the fonts there carry their
own licenses next to them.
