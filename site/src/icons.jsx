const paths = {
  search:"M18 10a8 8 0 1 1-16 0 8 8 0 1 1 16 0M16 16l6 6",
  moon:"M21 14A9.5 9.5 0 0 1 10 3a9.5 9.5 0 1 0 11 11Z",
  sun:"M17 12a5 5 0 1 1-10 0 5 5 0 1 1 10 0M12 2v2m0 16v2M2 12h2m16 0h2M5 5l1 1m12 12 1 1M5 19l1-1M18 6l1-1",
  arrow:"M4 12h16m-6-6 6 6-6 6", menu:"M3 6h18M3 12h18M3 18h18",
  copy:"M9 9h12v12H9zM15 5V3H3v12h2", check:"M4 12l5 5L20 6",
  terminal:"M2 4h20v16H2zM6 9l3 3-3 3m6 0h5",
  code:"M6 7l-5 5 5 5m12-10 5 5-5 5M14 4l-4 16",
  book:"M12 6Q7 3 2 5v14q5-2 10 1 5-3 10-1V5q-5-2-10 1",
  box:"M12 2l10 5v10l-10 5-10-5V7zM2 7l10 5 10-5M12 12v10M7 5l10 5"
};
export function Icon({ name }) {
  return <svg aria-hidden="true" className={`icon ${name}`} viewBox="0 0 24 24"><path d={paths[name]}/></svg>;
}
