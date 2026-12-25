# Third-party software

Serane itself is under the [Apache License, Version 2.0](LICENSE). The binary also contains, or is built with, the following.

| Component | Used for | License | Source |
|---|---|---|---|
| QuickJS (quickjs-ng) v0.18.0 | the `exec` tool's JavaScript engine, compiled into the binary (`-DSERANE_EXEC=OFF` leaves it out) | MIT | https://github.com/quickjs-ng/quickjs |
| AXTUI | the pixel interface on macOS, compiled into the binary (`-DSERANE_PIXEL_UI=OFF` leaves it out) | MIT | https://github.com/govijr/TUITron |
| libcurl | HTTP, linked from the system; compiled in at 8.24.0 in the static Linux build | curl (MIT-style) | https://curl.se |
| Mbed TLS 3.6.8 | TLS in the static Linux build, compiled in | Apache-2.0 | https://github.com/Mbed-TLS/mbedtls |
| Mozilla CA certificates (2026-12-03, as published by curl.se) | root certificates in the static Linux build, for systems that have none | MPL-2.0 | https://curl.se/docs/caextract.html |
| mimalloc 3.7.2 | the memory allocator of the static Linux build, compiled in | MIT | https://github.com/microsoft/mimalloc |
| musl, LLVM libc++ | the C and C++ libraries of the static Linux build, from Zig | MIT; Apache-2.0 with LLVM exception | https://musl.libc.org, https://libcxx.llvm.org |
| zlib 1.3.1 | gzip replies in the static Linux build, compiled in; also used by AXTUI, linked from the system | zlib | https://zlib.net |
| brotli 1.1.0 | brotli replies in the static Linux build, compiled in (decoder only) | MIT | https://github.com/google/brotli |
| nghttp2 1.65.0 | HTTP/2 in the static Linux build, compiled in | MIT | https://nghttp2.org |
| playwright-core 1.66.0 | optional browser control (`automation/`), downloaded when first used, not part of the binary | Apache-2.0 | https://github.com/microsoft/playwright |

QuickJS's notice: Copyright (c) 2017-2026 Fabrice Bellard, Copyright (c) 2017-2024 Charlie Gordon,
Copyright (c) 2023-2026 Ben Noordhuis, Copyright (c) 2023-2026 Saúl Ibarra Corretgé. Licensed under the MIT
License; the full text is in the QuickJS source.

libcurl's notice: Copyright (c) 1996 - 2026, Daniel Stenberg, <daniel@haxx.se>, and many contributors. Permission to
use, copy, modify, and distribute this software for any purpose with or without fee is hereby granted, provided that the
above copyright notice and this permission notice appear in all copies; the full text is in the curl source.

Files under `benchmarks/harnesses/outputs/` were written by the benchmarked agents; the fonts there carry their
own licenses next to them.
