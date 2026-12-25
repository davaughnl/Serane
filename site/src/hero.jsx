import { Horizon } from "./horizon.jsx";
import { Icon } from "./icons.jsx";

export function Hero() {
  return <section className="hero wrap">
    <div className="stage"><Horizon/>
      <div className="hero-text">
        <h1>A tiny, fast, & token efficient coding agent.</h1>
        <div className="actions">
          <div className="install"><code>Private preview — build from source</code></div>
          <a className="cta" href="#installation">Get started<Icon name="arrow"/></a>
        </div>
        <p><span>2.39 MB binary</span><i/><span>1.17 MB download</span><i/><span>~1,895-token prefix</span><i/><span>1.57 ms repeat search</span></p>
        <p className="stat-note">Linux x86-64 stripped; gzip-9 download; prefix via mock-endpoint capture (chars/4 estimate); search median in a 615-file repo.</p>
        <p>Free and open source (Apache-2.0). Bring your own provider key or plan.</p>
      </div>
    </div>
    <figure className="hero-shot">
      <img src="/serane-window.png" alt="SERANE pixel interface with conversations, the horizon splash, a file mention menu, and a changes panel" width="2420" height="1442" loading="eager"/>
      <figcaption>Real SERANE interface, rendered from the shipped UI code.</figcaption>
    </figure>
  </section>;
}
