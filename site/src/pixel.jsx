// Serane brand: lowercase wordmark with a teal cursor bar exactly as tall as the letterforms,
// and the favicon mark (white s + teal bar, equal height, on a dark rounded square).
// public/logo.svg, public/logo-dark.svg and public/favicon.svg are the same drawings as files.

export const palette = {
  ink: "#101426", teal: "#14b8a6", coral: "#ff7a66",
  violet: "#8b6cff", cyan: "#2fb9ff", pearl: "#f2f5ff"
};

export function Wordmark({ className = "" }) {
  return <span className={`wordmark ${className}`} aria-hidden="true">
    <span className="wordmark-text">serane</span>
    <span className="wordmark-bar"/>
  </span>;
}

export function LogoMark() {
  return <svg className="logo-mark" viewBox="0 0 64 64" aria-hidden="true">
    <rect width="64" height="64" rx="14" fill="#17171c"/>
    <text x="7" y="49" fill="#ffffff" fontFamily="'Serane Sans',system-ui,sans-serif" fontSize="63" fontWeight="500" letterSpacing="-3">s</text>
    <rect x="40" y="15" width="11" height="34" fill="#14b8a6"/>
  </svg>;
}
