- Use extendable and scalable architecture.
- Ask before keeping backward compatibility (mostly not needed).
- No file in the codebase should be larger than 700 lines (files older than this AGENTS.md file are exceptions)

## Project commands

- Configure with `cmake -S . -B build -DCMAKE_BUILD_TYPE=Release`.
- Build with `cmake --build build --parallel`.
- Test with `ctest --test-dir build --output-on-failure -j 3`.
- Check the diff with `git diff --check`. There is no separate project-wide lint target.
