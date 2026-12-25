import { Benchmark } from "./benchmark.jsx";
import { Features } from "./features.jsx";

// Top of the docs, under the hero: the measured numbers (benchmarks/launch-numbers.md), what it does and the benchmark.
export function Intro() {
  return <div className="intro">
    <p>Serane is written in C++20 and runs in your terminal or inside your apps. The verified Linux x86-64 text-only release is a <b>1.08 MB .tar.zst download</b> and <b>2.42 MB stripped on disk</b>, with a <b>~1,895-token</b> fixed prefix and <b>1.57 ms</b> median repeat file search in a 615-file repository. Earlier Apple Silicon measurements (2.5 MB on disk, 11.3 MB idle RSS, ~8 ms first output on an M4 Pro) are labeled separately in the benchmark notes.</p>
    <Features/>
    <Benchmark/>
  </div>;
}
