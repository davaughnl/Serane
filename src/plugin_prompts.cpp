// Plugin text: front matter, command arguments and the skill catalog.
#include <algorithm>
#include <cctype>
#include <iterator>
#include <sstream>

#include "plugins.hpp"
#include "tools.hpp"
#include "util.hpp"

namespace ax {

namespace {

constexpr size_t kMaxDescription = 500;  // bytes per skill in the catalog
constexpr size_t kMaxCatalog = 12000;

std::string one_line(std::string s) {
  std::replace_if(s.begin(), s.end(), [](char c) { return c == '\n' || c == '\r' || c == '\t'; }, ' ');
  return s;
}

// The command `text` starts with, among those a server answers (`answered`) or those sent to the model.
const PluginCommand* typed(const std::vector<Plugin>& plugins, const std::string& text, bool answered, std::string& arguments) {
  if (text.empty() || text[0] != '/') return nullptr;
  const size_t end = text.find_first_of(" \t\n");
  const std::string name = text.substr(0, end);
  for (const Plugin& p : plugins)
    for (const PluginCommand& c : p.commands)
      if (c.name == name && c.server.empty() != answered) {
        arguments = end == text.npos ? "" : trimmed(text.substr(end));
        return &c;
      }
  return nullptr;
}

}  // namespace

std::string FrontMatter::get(const std::string& key) const {
  for (const auto& [k, v] : fields)
    if (k == key) return v;
  return "";
}

namespace {

bool starts_indented(const std::string& line) { return !line.empty() && std::isspace(static_cast<unsigned char>(line[0])); }

// Takes one line of a header into `fields`.
void read_header_line(const std::string& line, decltype(FrontMatter::fields)& fields) {
  if (starts_indented(line)) {
    // An indented line continues the value above, as after `description: >`.
    const std::string more = trimmed(line);
    if (fields.empty() || more.empty()) return;
    std::string& value = fields.back().second;
    value += value.empty() ? more : " " + more;
    return;
  }
  const size_t colon = line.find(':');
  if (colon == line.npos || line[0] == '#') return;
  std::string value = trimmed(line.substr(colon + 1));
  const bool block_marker = value == ">" || value == "|" || value == ">-" || value == "|-";
  const bool quoted = value.size() > 1 && (value.front() == '"' || value.front() == '\'') && value.back() == value.front();
  if (block_marker) value.clear();
  else if (quoted) value = value.substr(1, value.size() - 2);
  fields.emplace_back(trimmed(line.substr(0, colon)), value);
}

// The word number of "$1" to "$9" at the start of `rest`, or -1. Longer numbers are amounts, such as $100.
int positional(std::string_view rest) {
  const auto digit = [&](size_t at) { return at < rest.size() && std::isdigit(static_cast<unsigned char>(rest[at])); };
  return rest.starts_with('$') && digit(1) && rest[1] != '0' && !digit(2) ? rest[1] - '1' : -1;
}

}  // namespace

FrontMatter parse_front_matter(const std::string& text) {
  const FrontMatter no_header{{}, text};
  std::istringstream in(text);
  std::string line;
  if (!std::getline(in, line) || trimmed(line) != "---") return no_header;
  FrontMatter out;
  while (std::getline(in, line)) {
    if (trimmed(line) != "---") {
      read_header_line(line, out.fields);
      continue;
    }
    std::ostringstream rest;
    rest << in.rdbuf();
    out.body = rest.str();
    return out;
  }
  return no_header;  // never closed, so it wasn't a header
}

std::string fill_arguments(const std::string& body, const std::string& args) {
  constexpr std::string_view kAll = "$ARGUMENTS";
  std::istringstream in(args);
  const std::vector<std::string> words{std::istream_iterator<std::string>(in), {}};
  std::string out;
  bool used = false;
  for (std::string_view rest = body; !rest.empty();) {
    size_t taken = 1;
    if (rest.starts_with(kAll)) {
      out += args;
      taken = kAll.size();
      used = true;
    } else if (const int word = positional(rest); word >= 0) {
      if (static_cast<size_t>(word) < words.size()) out += words[static_cast<size_t>(word)];
      taken = 2;
      used = true;
    } else {
      out += rest.front();
    }
    rest.remove_prefix(taken);
  }
  out = trimmed(out);
  return used || args.empty() ? out : out + "\n\n" + args;
}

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
