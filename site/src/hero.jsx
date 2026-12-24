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
        <p><span>2.5 MB binary</span><i/><span>11 MB idle memory</span><i/><span>~8 ms to first output</span></p>
        <p>Free and open source (Apache-2.0). Bring your own provider key or plan.</p>
      </div>
    </div>
  </section>;
}
