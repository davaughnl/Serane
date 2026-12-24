#include "plugins.hpp"

#include <sys/stat.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "digest.hpp"
#include "file_io.hpp"
#include "rpc.hpp"

namespace fs = std::filesystem;

namespace ax {

using json::Object;
using json::Value;

namespace {

constexpr size_t kMaxFiles = 20000;
constexpr uintmax_t kMaxBytes = 64u << 20;  // hashed at every start, for a project's plugin

std::string hex(const std::string& raw) {
  std::string out;
  for (unsigned char c : raw) out += "0123456789abcdef"[c >> 4], out += "0123456789abcdef"[c & 15];
  return out;
}

bool inside(const fs::path& path, const fs::path& dir) {
  return std::mismatch(dir.begin(), dir.end(), path.begin(), path.end()).first == dir.end();
}

// A regular file in the plugin, links resolved, or "" if there is none. A link must not lead to the user's other files.
std::string own_file(const fs::path& path, const Plugin& p) {
  std::error_code ec;
  const fs::path real = fs::canonical(path, ec);
  return !ec && fs::is_regular_file(real, ec) && inside(real, p.dir) ? real.string() : "";
}

// What is in dir/<sub>, in order. A folder can't be read is the same as one that isn't there.
std::vector<fs::path> listing(const fs::path& dir) {
  std::vector<fs::path> out;
  std::error_code ec;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) out.push_back(it->path());
  std::sort(out.begin(), out.end());
  return out;
}

bool word_name(const std::string& s) {
  return !s.empty() && s.size() <= 64 && s.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") == s.npos;
}

// ---- what a plugin can bring

struct Source {
  const Value& manifest;
  const std::string& cwd;
  std::vector<std::string>& warnings;  // what is left out
  std::string& error;                  // why the plugin can't be used at all
};

void load_servers(const Source& from, Plugin& p) {
  const Value* servers = from.manifest.find("mcpServers");
  if (!servers) return;
  std::string error;
  p.servers = parse_mcp_config(Value(Object{{"mcpServers", *servers}}).dump(), p.dir + "/plugin.json", error);
  if (!error.empty()) from.warnings.push_back("plugin " + p.name + ": " + error);
  for (McpServerConfig& s : p.servers) {
    if (s.name != p.name) s.name = p.name + "-" + s.name;
    s.plugin = true;
    if (s.type != "stdio") continue;
    // It starts in the plugin's folder, so its files can be named from there.
    s.cwd = (fs::path(p.dir) / s.cwd).lexically_normal().string();
    if (s.command.find('/') != s.command.npos && s.command[0] != '/' && s.command[0] != '~')
      s.command = (fs::path(p.dir) / s.command).lexically_normal().string();
    s.env.emplace_back("PIKACHU_PROJECT_DIR", from.cwd);
  }
}

void load_skills(const Source& from, Plugin& p) {
  for (const fs::path& dir : listing(fs::path(p.dir) / "skills")) {
    const std::string path = own_file(dir / "SKILL.md", p);
    if (path.empty()) continue;
    std::string text, error;
    if (!read_all(path, text, error)) {
      from.warnings.push_back("plugin " + p.name + ": " + error);
      continue;
    }
    const FrontMatter head = parse_front_matter(text);
    Skill s{head.get("name"), head.get("description"), path};
    if (s.name.empty()) s.name = dir.filename().string();
    if (!word_name(s.name) || s.description.empty())
      from.warnings.push_back("plugin " + p.name + ": skipped " + path + ": it needs a description, and a name of letters, digits, - and _");
    else p.skills.push_back(std::move(s));
  }
}

void load_commands(const Source& from, Plugin& p) {
  for (const fs::path& file : listing(fs::path(p.dir) / "commands")) {
    if (file.extension() != ".md") continue;
    const std::string path = own_file(file, p), name = file.stem().string();
    std::string text, error;
    if (path.empty() || !word_name(name)) error = "skipped " + file.string() + ": its name can have letters, digits, - and _";
    else if (read_all(path, text, error)) {
      FrontMatter head = parse_front_matter(text);
      if (head.body.find_first_not_of(" \t\r\n") == std::string::npos) error = "skipped " + path + ": it is empty";
      else p.commands.push_back({"/" + name, head.get("description"), std::move(head.body), "", "", ""});
    }
    if (!error.empty()) from.warnings.push_back("plugin " + p.name + ": " + error);
  }
}

// "commands": [{"name", "description", "server"}], which a server answers.
void load_answered_commands(const Source& from, Plugin& p) {  // after its servers
  const Value* list = from.manifest.find("commands");
  if (!list) return;
  if (!list->is_array()) from.warnings.push_back("plugin " + p.name + ": \"commands\" must be an array");
  for (const Value& v : list->items()) {
    const std::string &name = v["name"].as_str(), &wanted = v["server"].as_str();
    const McpServerConfig* server = nullptr;
    for (const McpServerConfig& s : p.servers)
      if (s.type == "stdio" && (wanted.empty() ? p.servers.size() == 1 : s.name == (wanted == p.name ? wanted : p.name + "-" + wanted))) server = &s;
    if (!word_name(name))
      from.warnings.push_back("plugin " + p.name + ": skipped a command: its name can have letters, digits, - and _");
    else if (!server)
      from.warnings.push_back("plugin " + p.name + ": skipped /" + name + ": \"server\" must name one of its MCP servers that has a command");
    else
      p.commands.push_back({"/" + name, v["description"].as_str(), "", name, server->name, server->source});
  }
}

void load_hooks(const Source& from, Plugin& p) {  // after its servers
  if (const Value* hooks = from.manifest.find("hooks"); hooks && !parse_hooks(*hooks, p.name, p.servers, p.hooks, from.error))
    from.error = p.dir + "/plugin.json: " + from.error;
}

constexpr void (*kLoaders[])(const Source&, Plugin&) = {load_servers, load_skills, load_commands, load_answered_commands, load_hooks};

// ---- the user's approvals of project plugins

// One line for each approval: a digest of where the plugin is and what was in it. Any change needs another.
std::string approval_line(const Plugin& p, const std::string& digest) { return hex(sha256(p.dir + '\0' + digest)); }
std::string approvals_file() { return expand_home("~/.pikachu/trusted-plugins"); }

bool approved(const std::string& line) {
  std::ifstream in(approvals_file());
  for (std::string l; std::getline(in, l);)
    if (l == line) return true;
  return false;
}

}  // namespace

bool valid_plugin_name(const std::string& name) {
  return !name.empty() && name.size() <= 40 && name[0] != '-' && name.back() != '-' &&
         name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") == name.npos;
}

std::string user_plugin_dir() { return expand_home("~/.pikachu/plugins"); }

std::string plugin_digest(const std::string& dir, std::string& error) {
  std::error_code ec;
  const fs::path root = fs::canonical(dir, ec);
  std::vector<fs::path> files;
  if (!ec)
    for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
      if (it->symlink_status(ec).type() != fs::file_type::directory) files.push_back(it->path());
      if (files.size() > kMaxFiles) {
        error = "it has more than " + std::to_string(kMaxFiles) + " files";
        return "";
      }
    }
  if (ec) {
    error = "can't read " + dir + ": " + ec.message();
    return "";
  }
  std::sort(files.begin(), files.end());
  Sha256 sum;
  uintmax_t total = 0;
  // Every part goes with its length, so different files can't add up to the same bytes.
  auto add = [&sum](const std::string& s) { sum.update(std::to_string(s.size()) + ":" + s); };
  for (const fs::path& file : files) {
    const std::string name = file.lexically_relative(root).string();
    struct stat st {};
    if (lstat(file.c_str(), &st) != 0) error = "can't read " + name;
    else if (S_ISLNK(st.st_mode)) {
      const fs::path target = fs::read_symlink(file, ec), real = fs::canonical(file, ec);
      if (ec || !inside(real, root)) error = name + " is a link that leads out of the plugin, or nowhere";
      add("link"), add(name), add(target.string());
    } else if (!S_ISREG(st.st_mode)) {
      error = name + " is not a regular file";
    } else {
      std::ifstream in(file, std::ios::binary);
      Sha256 content;
      std::string chunk(1 << 16, '\0');
      while (in && total <= kMaxBytes) {
        in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        content.update(std::string_view(chunk).substr(0, static_cast<size_t>(in.gcount())));
        total += static_cast<uintmax_t>(in.gcount());
      }
      if (total > kMaxBytes) error = "it is larger than " + std::to_string(kMaxBytes >> 20) + " MB";
      else if (!in.eof()) error = "can't read " + name;
      add(st.st_mode & 0111 ? "program" : "file"), add(name), add(content.finish());
    }
    if (!error.empty()) return "";
  }
  return hex(sum.finish());
}

bool read_plugin(const std::string& dir, const std::string& cwd, Plugin& out, std::string& error,
                 std::vector<std::string>& warnings) {
  std::error_code ec;
  out.dir = fs::canonical(dir, ec).string();
  const std::string path = ec ? "" : own_file(fs::path(out.dir) / "plugin.json", out);
  if (path.empty()) {
    error = "there is no plugin.json in " + dir;
    return false;
  }
  std::string text;
  Value manifest;
  if (!read_all(path, text, error)) return false;
  if (!json::try_parse(text, manifest, &error) || !manifest.is_object()) {
    error = path + ": " + (error.empty() ? "expected an object" : error);
    return false;
  }
  out.name = manifest["name"].as_str();
  out.version = manifest["version"].as_str();
  out.description = manifest["description"].as_str();
  if (!valid_plugin_name(out.name)) {
    error = path + ": \"name\" must be up to 40 lowercase letters, digits and dashes";
    return false;
  }
  for (auto load : kLoaders) load({manifest, cwd, warnings, error}, out);
  return error.empty();
}

std::shared_ptr<const PluginSet> load_plugins(const std::string& cwd, const PluginOptions& options,
                                              std::vector<std::string>& warnings) {
  std::vector<Plugin> found;
  std::vector<std::string> commands;
  std::error_code ec;
  const std::string user = user_plugin_dir(), project = cwd + "/.pikachu/plugins";
  const bool same = fs::equivalent(user, project, ec);
  for (const auto& [root, is_project] : {std::pair{user, false}, std::pair{project, true}}) {
    if (is_project && same) continue;
    for (const fs::path& dir : listing(root)) {
      const std::string folder = dir.filename().string();
      if (folder[0] == '.' || !fs::is_directory(dir, ec)) continue;
      Plugin p;
      p.project = is_project;
      std::string error, digest;
      std::vector<std::string> about;  // said only if the plugin is used
      if (is_project) digest = plugin_digest(dir.string(), error);  // before reading it, so what is read was approved
      if (!error.empty() || !read_plugin(dir.string(), cwd, p, error, about)) {
        warnings.push_back("skipped plugin " + folder + ": " + error);
        continue;
      }
      if (p.name != folder) {
        warnings.push_back("skipped plugin " + folder + ": its folder must have its name, " + p.name);
        continue;
      }
      if (std::any_of(found.begin(), found.end(), [&](const Plugin& other) { return other.name == p.name; })) {
        warnings.push_back("skipped the project's plugin " + p.name + ": you have one with that name");
        continue;
      }
      if (is_project)
        if (const std::string line = approval_line(p, digest); !approved(line)) {
          if (!options.approve) warnings.push_back("skipped plugin " + p.name + ": it is new or has changed, and you haven't approved it");
          if (!options.approve || !options.approve(p)) continue;
          fs::create_directories(fs::path(approvals_file()).parent_path(), ec);
          std::ofstream(approvals_file(), std::ios::app) << line << "\n";
        }
      warnings.insert(warnings.end(), about.begin(), about.end());
      for (PluginCommand& c : p.commands) {
        if ((options.taken && options.taken(c.name)) || std::count(commands.begin(), commands.end(), c.name))
          c.name = "/" + p.name + ":" + c.name.substr(1);
        commands.push_back(c.name);
      }
      found.push_back(std::move(p));
    }
  }
  return found.empty() ? nullptr : std::make_shared<const PluginSet>(std::move(found));
}

bool PluginSet::in_skill(const std::string& path) const {
  std::error_code ec;
  const fs::path real = fs::canonical(path, ec);
  if (ec) return false;
  for (const Plugin& p : plugins_)
    for (const Skill& s : p.skills)
      if (inside(real, fs::path(s.path).parent_path())) return true;
  return false;
}

}  // namespace ax
