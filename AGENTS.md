- Keep the architecture extendable and scalable.
- Ask before keeping backward compatibility. It is usually not needed.
- Keep files under 700 lines. Files older than this AGENTS.md are exempt.

## Project commands

- Configure: `cmake -S . -B build -DCMAKE_BUILD_TYPE=Release`
- Build: `cmake --build build --parallel`
- Test: `ctest --test-dir build --output-on-failure -j 3`
- Check the diff: `git diff --check`. There is no separate project-wide lint target.
