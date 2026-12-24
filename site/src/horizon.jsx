import { useEffect, useRef } from "react";
import { palette } from "./pixel.jsx";

const aurora = [palette.teal, palette.cyan, palette.violet, palette.coral];

// A steady pseudo-random value from 0 to 1 for a pair of integers.
function noise(x, y) {
  let h = Math.imul(x, 374761393) + Math.imul(y, 668265263) | 0;
  h = Math.imul(h ^ h >>> 13, 1274126177);
  return ((h ^ h >>> 16) >>> 0) / 4294967296;
}

function gradient(ctx, x0, x1) {
  const g = ctx.createLinearGradient(x0, 0, x1, 0);
  aurora.forEach((c, i) => g.addColorStop(i / (aurora.length - 1), c));
  return g;
}

// SERANE's still horizon: sparse stars, dotted orbit rings and a thin aurora line,
// with lots of negative space around the headline.
export function draw(ctx, { width, height }, time) {
  ctx.clearRect(0, 0, width, height);
  const cx = width / 2, cy = height * .46;
  // Stars.
  for (let i = 0; i < 90; i++) {
    const x = noise(i, 11) * width, y = noise(i, 23) * height;
    if (Math.abs(x - cx) < width * .3 && Math.abs(y - cy) < height * .22) continue;
    ctx.globalAlpha = .18 + .5 * (.5 + .5 * Math.sin(time * .7 + noise(i, 37) * 6.28));
    ctx.fillStyle = aurora[Math.floor(noise(i, 43) * aurora.length)];
    const s = noise(i, 41) > .85 ? 3 : 2;
    ctx.fillRect(Math.round(x), Math.round(y), s, s);
  }
  // Orbit rings.
  for (let ring = 0; ring < 3; ring++) {
    const rx = width * (.3 + ring * .075), ry = height * (.2 + ring * .09);
    const dots = 64 + ring * 20, phase = time * (.02 + ring * .008) * (ring % 2 ? -1 : 1);
    for (let i = 0; i < dots; i++) {
      const a = phase + i * 2 * Math.PI / dots;
      const x = cx + Math.cos(a) * rx, y = cy + Math.sin(a) * ry;
      if (x < 2 || x > width - 2 || y < 2 || y > height - 2) continue;
      ctx.globalAlpha = .5 - ring * .13;
      ctx.fillStyle = aurora[Math.min(3, Math.floor((.5 + .5 * Math.cos(a)) * 4))];
      const s = ring === 0 ? 3 : 2;
      ctx.fillRect(Math.round(x - s / 2), Math.round(y - s / 2), s, s);
    }
  }
  // Horizon line.
  const hw = width * .56;
  ctx.globalAlpha = .9;
  ctx.fillStyle = gradient(ctx, cx - hw / 2, cx + hw / 2);
  ctx.fillRect(Math.round(cx - hw / 2), Math.round(cy + height * .17), Math.round(hw), 2);
  ctx.globalAlpha = 1;
}

export function Horizon() {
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
  return <canvas className="horizon" ref={canvas} aria-hidden="true"/>;
}
