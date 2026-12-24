// The image that links to the site show on X, Slack and others. It isn't part of the site: `npm run og` saves it
// as public/og.png. Text is large, since feeds show it at about a third of its size.
import { useEffect, useRef } from "react";
import { createRoot } from "react-dom/client";
import "../style.css";
import "./card.css";
import { draw } from "../src/horizon.jsx";
import { LogoBolt, PixelMark } from "../src/pixel.jsx";

function Card() {
  const canvas = useRef(null);
  useEffect(() => {
    const ctx = canvas.current.getContext("2d");
    ctx.scale(2, 2);
    draw(ctx, { width: 600, height: 315 }, 1.8);
  }, []);
  return <div className="card"><canvas ref={canvas} width="1200" height="630"/>
    <div className="brand"><LogoBolt/><PixelMark color="currentColor"/></div>
    <p>A tiny, fast, & token efficient coding agent.</p>
  </div>;
}
createRoot(document.getElementById("root")).render(<Card/>);
