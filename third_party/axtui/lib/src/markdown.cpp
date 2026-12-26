#include "axtui/markdown.hpp"

#include <sstream>

#include "axtui/text.hpp"

namespace axtui {

static std::vector<Span> inline_spans(const std::string& s, const Theme& t, bool bold) {
  std::vector<Span> out;
  std::string plain;
  auto flush = [&] {
    if (!plain.empty()) out.push_back({plain, bold ? t.strong : t.fg, bold});
    plain.clear();
  };
  for (size_t i = 0; i < s.size();) {
    if (s[i] == '`') {
      size_t end = s.find('`', i + 1);
      flush();
      out.push_back({s.substr(i + 1, end == std::string::npos ? end : end - i - 1), t.code, bold});
      i = end == std::string::npos ? s.size() : end + 1;
    } else if (s.compare(i, 2, "**") == 0 && (bold || s.find("**", i + 2) != std::string::npos)) {
      flush();
      bold = !bold;
      i += 2;
    } else {
      plain += s[i++];
    }
  }
  flush();
  return out;
}

Node markdown(const std::string& source, const Look& look) {
  const Theme& t = look.theme;
  const float ch = look.ch, lh = look.lh;
  std::vector<Node> out;
  std::istringstream in(visible(source));
  std::string line, code;
  bool in_code = false;
  auto end_code = [&] {
    if (!code.empty()) code.pop_back();
    out.push_back(col({text(code, t.fg)}).pad(ch * 1.5f, lh * 0.4f).fill(t.panel, ch * 0.7f));
    code.clear();
  };
  while (std::getline(in, line)) {
    const size_t first = line.find_first_not_of(' ');
    if (first != std::string::npos && line.compare(first, 3, "```") == 0) {
      if (in_code) end_code();
      in_code = !in_code;
    } else if (in_code) {
      code += line + "\n";
    } else if (first == std::string::npos) {
      if (!out.empty()) out.push_back(space(lh * 0.5f));
    } else if (line[0] == '#' && line.find_first_not_of('#') != std::string::npos && line[line.find_first_not_of('#')] == ' ') {
      out.push_back(rich(inline_spans(line.substr(line.find_first_not_of('#') + 1), t, true)));
    } else if ((line[first] == '-' || line[first] == '*') && line.size() > first + 1 && line[first + 1] == ' ') {
      out.push_back(row({text("•", t.faint).width(ch * 2), rich(inline_spans(line.substr(first + 2), t, false)).grow()})
                        .indent(static_cast<float>(first) * ch));
    } else {
      size_t dot = first;
      while (dot < line.size() && line[dot] >= '0' && line[dot] <= '9') ++dot;
      if (dot > first && dot - first < 4 && line.compare(dot, 2, ". ") == 0)
        out.push_back(row({text(line.substr(first, dot - first + 1), t.muted).width(ch * static_cast<float>(dot - first + 2)),
                           rich(inline_spans(line.substr(dot + 2), t, false)).grow()})
                          .indent(static_cast<float>(first) * ch));
      else
        out.push_back(rich(inline_spans(line, t, false)));
    }
  }
  if (in_code) end_code();
  return col(std::move(out));
}

}  // namespace axtui
