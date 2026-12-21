import { Benchmark } from "./benchmark.jsx";

// Top of the docs, under the hero: the launch numbers (benchmarks/launch-numbers.md) and the benchmark.
export function Intro() {
  return <div className="intro">
    <p>Pikachu is written in C++20 and runs in your terminal or inside your apps. The binary is <b>4.6 MB</b>, about <b>65× smaller</b> than Claude Code (310 MB). An open session uses <b>8.8 MB</b> of memory, <b>17× less</b> than Claude Code and 8× less than Codex. It shows its first output in <b>~9 ms</b>, about <b>9× faster</b> than Claude Code.</p>
    <Benchmark/>
  </div>;
}
