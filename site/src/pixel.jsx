// Pixel art shared with the terminal UI: same palette and wordmark as src/ui.

export const palette = {
  navy: "#1d1e33", yellow: "#ffcb1f", red: "#ff4127",
  blue: "#3f66ff", pink: "#ff8fb6", cream: "#f6f0e4"
};

// PIKACHU, one block between letters (copied from src/ui/logo.cpp).
const mark = [
  "####..#####.##..#..###...####.##.##.##.##",
  "##..#...#...##.#..##.##.##....##.##.##.##",
  "##..#...#...####..##.##.##....##.##.##.##",
  "####....#...###...#####.##....#####.##.##",
  "##......#...####..##.##.##....##.##.##.##",
  "##......#...##.#..##.##.##....##.##.##.##",
  "##....#####.##..#.##.##..####.##.##..###.",
];

function cells(draw) {
  return mark.flatMap((row, y) => [...row].flatMap((c, x) => c === "#" ? [draw(x, y)] : []));
}

export function PixelMark({ color = palette.cream, shadow, className = "", label = "Pikachu" }) {
  const w = mark[0].length, h = mark.length, o = shadow ? .3 : 0;
  return <svg className={`pixel-mark ${className}`} viewBox={`0 0 ${w + o} ${h + o}`} role="img" aria-label={label} shapeRendering="crispEdges">
    {shadow && <path fill={shadow} d={cells((x, y) => `M${x + o} ${y + o}h1v1h-1z`).join("")}/>}
    <path fill={color} d={cells((x, y) => `M${x} ${y}h1v1h-1z`).join("")}/>
  </svg>;
}

// App icon: a black tile with a few hanging bars.
export function LogoTile() {
  const cols = [[palette.red, 4], [palette.yellow, 2], [palette.blue, 5], [palette.pink, 3], [palette.yellow, 5], [palette.cream, 2]];
  return <svg className="tile" viewBox="0 0 8 8" aria-hidden="true" shapeRendering="crispEdges">
    <rect width="8" height="8" rx="1.8" fill="#000"/>
    {cols.map(([fill, h], i) => <rect key={i} x={1 + i} y="1" width="1" height={h} fill={fill}/>)}
  </svg>;
}
