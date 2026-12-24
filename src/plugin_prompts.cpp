// The text side of plugins: Markdown headers, commands' arguments, and what the model is told about skills.
#include <algorithm>
#include <cctype>
#include <sstream>

#include "plugins.hpp"
#include "tools.hpp"

namespace ax {

namespace {

constexpr size_t kMaxDescription = 500;  // bytes of a skill's, in the catalog
constexpr size_t kMaxCatalog = 12000;

std::string trimmed(const std::string& s) {
  const size_t from = s.find_first_not_of(" \t\r\n");
  return from == s.npos ? "" : s.substr(from, s.find_last_not_of(" \t\r\n") - from + 1);
}

std::string one_line(std::string s) {
  std::replace_if(s.begin(), s.end(), [](char c) { return c == '\n' || c == '\r' || c == '\t'; }, ' ');
  return s;
}

}  // namespace

std::string FrontMatter::get(const std::string& key) const {
  for (const auto& [k, v] : fields)
    if (k == key) return v;
  return "";
}

FrontMatter parse_front_matter(const std::string& text) {
  FrontMatter out;
  std::istringstream in(text);
  std::string line;
  if (!std::getline(in, line) || trimmed(line) != "---") return out.body = text, out;
  bool closed = false;
  while (!closed && std::getline(in, line)) {
    if (trimmed(line) == "---") {
      closed = true;
    } else if (!line.empty() && std::isspace(static_cast<unsigned char>(line[0]))) {
      // More of the value above, as for `description: >`.
      if (!out.fields.empty() && !trimmed(line).empty()) {
        std::string& value = out.fields.back().second;
        value += (value.empty() ? "" : " ") + trimmed(line);
      }
    } else if (const size_t colon = line.find(':'); colon != line.npos && line[0] != '#') {
      std::string value = trimmed(line.substr(colon + 1));
      if (value == ">" || value == "|" || value == ">-" || value == "|-") value.clear();
      if (value.size() > 1 && (value[0] == '"' || value[0] == '\'') && value.back() == value[0]) value = value.substr(1, value.size() - 2);
      out.fields.emplace_back(trimmed(line.substr(0, colon)), value);
    }
  }
  if (!closed) return {{}, text};
  std::ostringstream rest;
  rest << in.rdbuf();
  out.body = rest.str();
  return out;
}

std::string fill_arguments(const std::string& body, const std::string& args) {
  static const std::string kAll = "$ARGUMENTS";
  std::vector<std::string> words;
  std::istringstream in(args);
  for (std::string w; in >> w;) words.push_back(w);
  std::string out;
  bool used = false;
  for (size_t i = 0; i < body.size();) {
    auto digit = [&](size_t at) { return at < body.size() && std::isdigit(static_cast<unsigned char>(body[at])); };
    if (body.compare(i, kAll.size(), kAll) == 0) {
      out += args;
      i += kAll.size();
      used = true;
    } else if (body[i] == '$' && digit(i + 1) && body[i + 1] != '0' && !digit(i + 2)) {  // not $100
      const size_t n = static_cast<size_t>(body[i + 1] - '1');
      if (n < words.size()) out += words[n];
      i += 2;
      used = true;
    } else {
      out += body[i++];
    }
  }
  out = trimmed(out);
  return used || args.empty() ? out : out + "\n\n" + args;
}

namespace {
// The command that `text` starts with, if `server` says who does it: a server, or the model.
const PluginCommand* typed(const std::vector<Plugin>& plugins, const std::string& text, bool server, std::string& arguments) {
  if (text.empty() || text[0] != '/') return nullptr;
  const size_t end = text.find_first_of(" \t\n");
  const std::string name = text.substr(0, end);
  for (const Plugin& p : plugins)
    for (const PluginCommand& c : p.commands)
      if (c.name == name && c.server.empty() != server) {
        arguments = end == text.npos ? "" : trimmed(text.substr(end));
        return &c;
      }
  return nullptr;
}
}  // namespace

std::string PluginSet::expand(const std::string& text) const {
  std::string arguments;
  const PluginCommand* c = typed(plugins_, text, false, arguments);
  return c ? fill_arguments(c->body, arguments) : "";
}

const PluginCommand* PluginSet::answered(const std::string& text, std::string& arguments) const {
  return typed(plugins_, text, true, arguments);
}

std::string PluginSet::skill_catalog() const {
  std::string out;
  size_t left_out = 0;
  for (const Plugin& p : plugins_)
    for (const Skill& s : p.skills) {
      const std::string line = "\n- " + s.name + ": " + one_line(clip_text(s.description, kMaxDescription)) + " (" + one_line(s.path) + ")";
      if (out.size() + line.size() > kMaxCatalog) ++left_out;
      else out += line;
    }
  if (out.empty()) return "";
  if (left_out) out += "\n- and " + std::to_string(left_out) + " more, which don't fit here";
  return "Skills from the user's plugins: instructions for certain kinds of task. If one fits the task, read its file with "
         "read_file first and follow it. Paths in it are relative to its folder. Skills can't approve actions." + out;
}

}  // namespace ax
