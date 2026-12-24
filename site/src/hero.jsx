import { script } from "../pages.js";
import { Horizon } from "./horizon.jsx";
import { CopyButton } from "./copy.jsx";
import { StarNote } from "./github.jsx";
import { Icon } from "./icons.jsx";

export function Hero() {
  return <section className="hero wrap"><StarNote/>
    <div className="stage"><Horizon/>
      <div className="hero-text">
        <h1>A tiny, fast, & token efficient coding agent.</h1>
        <div className="actions">
          <div className="install"><code>{script}</code><CopyButton source={script} label="Copy install command"/></div>
          <a className="cta" href="#installation">Get started<Icon name="arrow"/></a>
        </div>
        <p><span>2.4 MB binary</span><i/><span>11 MB idle memory</span><i/><span>~8 ms to first output</span></p>
      </div>
    </div>
  </section>;
}
