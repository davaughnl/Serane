#include "axtui/theme.hpp"
#include "axtui/terminal.hpp"

namespace axtui {

Theme Theme::for_background(Color bg) {
  Theme t;
  t.bg = bg;
  t.bg.a = 1;
  t.dark = bg.r * 0.299f + bg.g * 0.587f + bg.b * 0.114f < 128;
  // Colours are darker on light backgrounds, to stay readable.
  t.fg = rgb(t.dark ? 0xe6e6e6 : 0x262626);
  t.strong = rgb(t.dark ? 0xffffff : 0x000000);
  t.muted = mix(t.bg, t.fg, t.dark ? 0.60f : 0.72f);
  t.faint = mix(t.bg, t.fg, t.dark ? 0.40f : 0.55f);
  t.line = mix(t.bg, t.fg, 0.13f);
  t.panel = mix(t.bg, t.fg, 0.055f);
  t.blue = rgb(t.dark ? 0x3b82f6 : 0x2563eb);
  t.amber = rgb(t.dark ? 0xfbbf24 : 0xa16207);
  t.green = rgb(t.dark ? 0x4ade80 : 0x15803d);
  t.red = rgb(t.dark ? 0xf87171 : 0xdc2626);
  t.violet = rgb(t.dark ? 0xa78bfa : 0x7c3aed);
  t.cyan = rgb(t.dark ? 0x22d3ee : 0x0e7490);
  t.pink = rgb(t.dark ? 0xf472b6 : 0xbe185d);
  t.code = mix(t.fg, t.blue, t.dark ? 0.45f : 0.7f);
  return t;
}

Theme Theme::for_terminal(Color bg, const TerminalColors& colors) {
  Theme t = for_background(bg);
  const auto foreground = colors.foreground ? colors.foreground : colors.palette[7];
  if (foreground) {
    t.fg = *foreground;
    t.strong = t.fg;
    t.muted = mix(t.bg, t.fg, t.dark ? 0.72f : 0.78f);
    t.faint = mix(t.bg, t.fg, t.dark ? 0.52f : 0.58f);
    t.line = mix(t.bg, t.fg, 0.18f);
    t.panel = mix(t.bg, t.fg, 0.07f);
  }
  if (colors.palette[1]) t.red = *colors.palette[1];
  if (colors.palette[2]) t.green = *colors.palette[2];
  if (colors.palette[3]) t.amber = *colors.palette[3];
  if (colors.palette[4]) t.blue = *colors.palette[4];
  if (colors.palette[5]) t.violet = t.pink = *colors.palette[5];
  if (colors.palette[6]) t.cyan = *colors.palette[6];
  t.code = mix(t.fg, t.blue, 0.45f);
  return t;
}

Look Look::raised() const {
  Look l = *this;
  l.theme.bg = theme.panel;
  l.theme.panel = mix(theme.panel, theme.fg, 0.07f);
  l.theme.line = mix(theme.panel, theme.fg, 0.17f);
  return l;
}

}  // namespace axtui
