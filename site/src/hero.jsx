import { brew } from "../pages.js";
import { Bars } from "./bars.jsx";
import { CopyButton } from "./copy.jsx";
import { StarNote } from "./github.jsx";
import { Icon } from "./icons.jsx";

export function Hero() {
  return <section className="hero wrap"><StarNote/>
    <div className="stage"><Bars/>
      <div className="hero-text">
        <h1>A tiny, fast, & token efficient coding agent.</h1>
        <div className="actions">
          <div className="install"><code>{brew}</code><CopyButton source={brew} label="Copy install command"/></div>
          <a className="cta" href="#installation">Get started<Icon name="arrow"/></a>
        </div>
        <p><span>4.6 MB binary</span><i/><span>8.8 MB idle memory</span><i/><span>~9 ms to first output</span></p>
      </div>
    </div>
  </section>;
}
