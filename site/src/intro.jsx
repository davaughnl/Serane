import { Benchmark } from "./benchmark.jsx";
import { Features } from "./features.jsx";

// Top of the docs, under the hero: the measured numbers (benchmarks/launch-numbers.md), what it does and the benchmark.
export function Intro() {
  return <div className="intro">
    <p>Pikachu is written in C++20 and runs in your terminal or inside your apps. On an Apple silicon Mac the binary is <b>2.3 MB</b>, about <b>135× smaller</b> than Claude Code (310 MB). An open session uses <b>11 MB</b> of memory, <b>13× less</b> than Claude Code and 7× less than Codex. It shows its first output in <b>~19 ms</b>, about <b>4× faster</b> than Claude Code.</p>
    <Features/>
    <Benchmark/>
  </div>;
}
