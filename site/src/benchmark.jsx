// Totals over seven Terminal-Bench 4.1 tasks, three runs of each per agent (21 runs an agent), measured 2026-12-19.
// Source: results/medium (5 tasks) and results/hard (2 tasks) of terminal-bench-4.1 in govijr/bolt-race.
const rows = [
  ["Input tokens", "3.27M", "7.64M", "serane"],
  ["Model requests", "194", "250", "serane"],
  ["Cost at API prices", "$8.95", "$10.30", "serane"],
  ["Output tokens", "114K", "98K", "codex"],
  ["Total time", "54 min", "48 min", "codex"],
  ["Runs passed", "7 of 21", "6 of 21"],
];

export function Benchmark() {
  return <section className="bench" aria-labelledby="benchmark">
    <h2 id="benchmark">Less than half the input tokens of Codex</h2>
    <p>Across seven Terminal-Bench tasks on the same model, Serane sent <b>57% fewer input tokens</b>, made <b>22% fewer requests</b> and cost <b>13% less</b>. Codex finished sooner, and the two passed about as many runs.</p>
    <table>
      <thead><tr><th scope="col"><span className="sr">Measure</span></th><th scope="col">Serane</th><th scope="col">Codex</th></tr></thead>
      <tbody>{rows.map(([name, serane, codex, best]) => <tr key={name}><th scope="row">{name}</th>
        <td className={best === "serane" ? "best" : ""}>{serane}</td><td className={best === "codex" ? "best" : ""}>{codex}</td></tr>)}</tbody>
    </table>
    <p className="fine">Totals for three runs of each task per agent. An earlier Serane build and Codex 0.178.0 on gpt-6.3-astra, at medium effort for five tasks and high for two. Tasks from Terminal-Bench 4.1, run locally on macOS; not an official Terminal-Bench score.</p>
  </section>;
}
