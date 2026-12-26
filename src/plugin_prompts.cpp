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

// The command of that name, among those a server answers (`answered`) or those sent to the model.
const PluginCommand* find_command(const std::vector<Plugin>& plugins, const std::string& name, bool answered) {
  for (const Plugin& p : plugins)
    for (const PluginCommand& c : p.commands)
      if (c.name == name && c.server.empty() != answered) return &c;
  return nullptr;
}

// The command `text` starts with, and what follows it.
const PluginCommand* typed(const std::vector<Plugin>& plugins, const std::string& text, bool answered, std::string& arguments) {
  if (!text.starts_with('/')) return nullptr;
  const size_t end = text.find_first_of(" \t\n");
  const PluginCommand* command = find_command(plugins, text.substr(0, end), answered);
  if (command) arguments = end == text.npos ? "" : trimmed(text.substr(end));
  return command;
}

std::string catalog_line(const Skill& s) {
  return "\n- " + s.name + ": " + one_line(clip_text(s.description, kMaxDescription)) + " (" + one_line(s.path) + ")";
}

}  // namespace

std::string FrontMatter::get(const std::string& key) const {
  for (const auto& [k, v] : fields)
    if (k == key) return v;
  return "";
}

namespace {

bool starts_indented(const std::string& line) { return !line.empty() && std::isspace(static_cast<unsigned char>(line[0])); }

// An indented line continues the value above, as after `description: >`.
void continue_value(const std::string& line, decltype(FrontMatter::fields)& fields) {
  const std::string more = trimmed(line);
  if (fields.empty() || more.empty()) return;
  std::string& value = fields.back().second;
  if (!value.empty()) value += " ";
  value += more;
}

// What a value written after its key stands for.
std::string header_value(const std::string& written) {
  if (written == ">" || written == "|" || written == ">-" || written == "|-") return "";  // the lines below have it
  const bool quoted = written.size() > 1 && (written.front() == '"' || written.front() == '\'') &&
                      written.back() == written.front();
  return quoted ? written.substr(1, written.size() - 2) : written;
}

// Takes one line of a header into `fields`.
void read_header_line(const std::string& line, decltype(FrontMatter::fields)& fields) {
  if (starts_indented(line)) return continue_value(line, fields);
  const size_t colon = line.find(':');
  if (colon == line.npos || line[0] == '#') return;
  fields.emplace_back(trimmed(line.substr(0, colon)), header_value(trimmed(line.substr(colon + 1))));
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
  const auto fence = [&] { return trimmed(line) == "---"; };
  if (!std::getline(in, line) || !fence()) return no_header;
  FrontMatter out;
  while (std::getline(in, line) && !fence()) read_header_line(line, out.fields);
  if (!in) return no_header;  // never closed, so it wasn't a header
  out.body.assign(std::istreambuf_iterator<char>(in), {});
  return out;
}

std::string fill_arguments(const std::string& body, const std::string& args) {
  constexpr std::string_view kAll = "$ARGUMENTS";
  std::istringstream in(args);
  const std::vector<std::string> words{std::istream_iterator<std::string>(in), {}};
  std::string out;
  bool used = false;
  size_t from = 0;  // of what hasn't been copied
  for (size_t at = body.find('$'); at != std::string::npos; at = body.find('$', std::max(at + 1, from))) {
    const std::string_view rest = std::string_view(body).substr(at);
    const bool all = rest.starts_with(kAll);
    const int word = all ? -1 : positional(rest);
    if (!all && word < 0) continue;
    out.append(body, from, at - from);
    if (all) out += args;
    else if (static_cast<size_t>(word) < words.size()) out += words[static_cast<size_t>(word)];
    from = at + (all ? kAll.size() : 2);
    used = true;
  }
  out.append(body, from);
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

std::vector<Skill> PluginSet::skills() const {
  std::vector<Skill> out = folder_skills_;
  for (const Plugin& p : plugins_) out.insert(out.end(), p.skills.begin(), p.skills.end());
  return out;
}

std::string PluginSet::skill_catalog() const {
  std::string listed;
  size_t left_out = 0;
  for (const Skill& skill : skills()) {
    const std::string line = catalog_line(skill);
    if (listed.size() + line.size() > kMaxCatalog) ++left_out;
    else listed += line;
  }
  if (listed.empty()) return "";
  if (left_out) listed += "\n- and " + std::to_string(left_out) + " more, which don't fit here";
  const std::string from = folder_skills_.empty() ? "Skills from the user's plugins" : "Skills from skills folders and plugins";
  return from + ": instructions for certain kinds of task. If one fits the task, read its file with "
                "read_file first and follow it. Paths in it are relative to its folder. Skills can't approve actions." + listed;
}

}  // namespace ax
