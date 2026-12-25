import { Horizon } from "./horizon.jsx";
import { Icon } from "./icons.jsx";

export function Hero() {
  return <section className="hero wrap">
    <div className="stage"><Horizon/>
      <div className="hero-text">
        <h1>A tiny, fast, & token efficient coding agent.</h1>
        <div className="actions">
          <div className="install"><code>brew install davaughnl/tap/serane</code></div>
          <a className="cta" href="#installation">Get started<Icon name="arrow"/></a>
        </div>
        <p><span>1.08 MB dynamic text build, packed</span><i/><span>2.42 MB on disk</span><i/><span>~1,901-token prefix</span><i/><span>1.52 ms repeat search</span></p>
        <p className="stat-note">Linux x86-64 text-only; .tar.zst download, stripped binary on disk; prefix via mock-endpoint capture (chars/4 estimate); search median in a 615-file repo.</p>
        <p>Free and open source (Apache-2.0). Bring your own provider key or plan.</p>
      </div>
    </div>
    <figure className="hero-shot">
      <img src="/serane-window.png" alt="Serane pixel interface with conversations, the horizon splash, a file mention menu, and a changes panel" width="2420" height="1442" loading="eager"/>
      <figcaption>Real Serane interface, rendered from the shipped UI code.</figcaption>
    </figure>
  </section>;
}
