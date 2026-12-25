// Pixel art shared with the terminal UI: same palette and wordmark as src/ui.

export const palette = {
  ink: "#101426", teal: "#14d8b8", coral: "#ff7a66",
  violet: "#8b6cff", cyan: "#2fb9ff", pearl: "#f2f5ff"
};

// Serane, one block between letters (copied from src/ui/logo.cpp).
const mark = [
  ".###.####.###...##..#..#.####",
  "#....#....#..#.#..#.##.#.#...",
  "#....#....#..#.#..#.##.#.#...",
  ".##..###..###..####.#.##.###.",
  "...#.#....#.#..#..#.#.##.#...",
  "...#.#....#..#.#..#.#..#.#...",
  "###..####.#..#.#..#.#..#.####",
];

function cells(draw) {
  return mark.flatMap((row, y) => [...row].flatMap((c, x) => c === "#" ? [draw(x, y)] : []));
}

export function PixelMark({ color = palette.pearl, className = "", label = "Serane" }) {
  return <svg className={`pixel-mark ${className}`} viewBox={`0 0 ${mark[0].length} ${mark.length}`} role="img" aria-label={label} shapeRendering="crispEdges">
    <path fill={color} d={cells((x, y) => `M${x} ${y}h1v1h-1z`).join("")}/>
  </svg>;
}

// Logo: white lowercase s and a teal cursor bar of equal height on a dark rounded square.
// public/logo.svg is the same drawing, for the favicon.
const sMark = [".###.", "#....", "#....", ".##..", "...#.", "...#.", "###.."];

export function LogoMark() {
  const cells = sMark.flatMap((row, y) => [...row].flatMap((c, x) => c === "#" ? [`M${x + 1} ${y + 1}h1v1h-1z`] : []));
  return <svg className="logo-mark" viewBox="0 0 11 9" aria-hidden="true">
    <rect width="11" height="9" rx="2" fill="#17171c"/>
    <path fill="#ffffff" d={cells.join("")} shapeRendering="crispEdges"/>
    <rect x="7" y="1" width="2" height="7" fill="#14b8a6"/>
  </svg>;
}
