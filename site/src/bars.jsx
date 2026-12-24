import { useEffect, useRef } from "react";
import { palette } from "./pixel.jsx";

const colors = [palette.yellow, palette.red, palette.pink, palette.blue, palette.yellow];

// A steady pseudo-random value from 0 to 1 for a pair of integers.
function noise(x, y) {
  let h = Math.imul(x, 374761393) + Math.imul(y, 668265263) | 0;
  h = Math.imul(h ^ h >>> 13, 1274126177);
  return ((h ^ h >>> 16) >>> 0) / 4294967296;
}

// Bend a ribbon of terminal pixels around each side of the headline.
export function draw(ctx, { width, height }, time) {
  const pitch = width < 600 ? 8 : 10;
  const cols = Math.floor(width / pitch), rows = Math.floor(height / pitch);
  ctx.clearRect(0, 0, width, height);
  for (let x = 0; x < cols; x++) {
    const u = (x + .5) / cols;
    const side = Math.abs(u - .5) * 2;
    const wave = .5 + .26 * Math.sin(u * 12 + time * .23) + .09 * Math.cos(u * 23 - time * .17);
    for (let y = 0; y < rows; y++) {
      const v = (y + .5) / rows;
      const edge = Math.min(1, v * 9, (1 - v) * 9, u * 35, (1 - u) * 35);
      const distance = Math.hypot(side, (v - .5) * 1.6);
      const fade = Math.max(0, Math.min(1, (distance - .51) * 2.3));
      const density = Math.exp(-24 * (v - wave) ** 2);
      const intensity = edge * fade * (.18 + .82 * density) * noise(x, y);
      if (intensity < .045) continue;
      const size = Math.round(2 + intensity * 6);
      const band = 5 * v + 3 * u + .6 * noise(x, y + 73);
      ctx.fillStyle = colors[Math.floor(band) % colors.length];
      ctx.globalAlpha = intensity;
      ctx.fillRect(Math.round(width / 2 + (x - cols / 2 + .5) * pitch - size / 2),
        Math.round(height / 2 + (y - rows / 2 + .5) * pitch - size / 2), size, size);
    }
  }
}

export function Bars() {
  const canvas = useRef(null);
  useEffect(() => {
    const el = canvas.current, ctx = el.getContext("2d");
    const still = matchMedia("(prefers-reduced-motion: reduce)");
    let size, frame = 0, visible = true, time = 0, last = 0;

    const paint = () => draw(ctx, size, still.matches ? 1.8 : time);
    function loop(now) {
      if (now - last >= 1000 / 24) {
        time += Math.min(.1, (now - last) / 1000);
        last = now;
        paint();
      }
      frame = requestAnimationFrame(loop);
    }
    function update() {
      cancelAnimationFrame(frame);
      if (still.matches) paint();
      else if (visible) { last = performance.now(); frame = requestAnimationFrame(loop); }
    }
    function measure() {
      const box = el.getBoundingClientRect(), ratio = devicePixelRatio || 1;
      el.width = Math.round(box.width * ratio);
      el.height = Math.round(box.height * ratio);
      ctx.setTransform(ratio, 0, 0, ratio, 0, 0);
      size = box;
      paint();
    }
    measure();
    update();
    const resize = new ResizeObserver(measure);
    resize.observe(el);
    const seen = new IntersectionObserver(([entry]) => { visible = entry.isIntersecting; update(); });
    seen.observe(el);
    still.addEventListener("change", update);
    return () => {
      cancelAnimationFrame(frame);
      resize.disconnect();
      seen.disconnect();
      still.removeEventListener("change", update);
    };
  }, []);
  return <canvas className="bars" ref={canvas} aria-hidden="true"/>;
}
