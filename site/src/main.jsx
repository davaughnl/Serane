import { useEffect, useRef, useState } from "react";
import { createRoot } from "react-dom/client";
import "../style.css";
import { Header, Footer } from "./navigation.jsx";
import { Search } from "./search.jsx";
import { Docs } from "./docs.jsx";
import { Hero } from "./hero.jsx";

function App() {
  const [theme, setTheme] = useState(document.documentElement.dataset.theme || "light");
  const dialog = useRef(null);
  useEffect(() => {
    if (location.hash) requestAnimationFrame(() => document.getElementById(location.hash.slice(1))?.scrollIntoView());
  }, []);
  function toggleTheme() {
    const next = theme === "dark" ? "light" : "dark";
    document.documentElement.dataset.theme = next;
    try { localStorage.theme = next; } catch {}
    setTheme(next);
  }
  const openSearch = () => dialog.current.showModal();
  return <><Header onTheme={toggleTheme} onSearch={openSearch}/>
    <main><Hero/><Docs onSearch={openSearch}/></main><Footer/><Search dialogRef={dialog}/></>;
}
createRoot(document.getElementById("root")).render(<App/>);
