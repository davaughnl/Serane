import { PixelMark, palette } from "./pixel.jsx";

// Top of the docs: the wordmark and the launch numbers (benchmarks/launch-numbers.md).
export function Intro() {
  return <div className="intro mb-12">
    <h1><PixelMark className="intro-mark" shadow={palette.red}/></h1>
    <p>A fast, minimal coding agent for your terminal and your apps, written in C++20. The binary is <b>4.6 MB</b>, about <b>65× smaller</b> than Claude Code (310 MB). An open session uses <b>8.8 MB</b> of memory, <b>17× less</b> than Claude Code (8× less than Codex). It shows its first output in <b>~9 ms</b>, about <b>9× faster</b>, and <code>--version</code> returns in <b>3.2 ms</b>.</p>
    <p>On the same task and model as Codex, Pikachu made <b>23 model calls instead of 27</b>, used <b>half the input tokens</b> (640K vs 1.30M) and cost <b>$1.56 instead of $1.66</b>.</p>
  </div>;
}
