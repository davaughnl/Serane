#include "plugins.hpp"

#include <sys/stat.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "digest.hpp"
#include "file_io.hpp"
#include "rpc.hpp"
#include "util.hpp"

namespace fs = std::filesystem;

namespace ax {

using json::Object;
using json::Value;

namespace {

constexpr size_t kMaxFiles = 20000;
constexpr uintmax_t kMaxBytes = 64u << 20;  // a project's plugin is hashed at every start

// A plugin file's resolved path, or "". A link may not lead out to the user's other files.
std::string own_file(const fs::path& path, const std::string& dir) {
  std::error_code ec;
  const fs::path real = fs::canonical(path, ec);
  return !ec && fs::is_regular_file(real, ec) && path_inside(real, dir) ? real.string() : "";
}

// Sorted entries; none for a folder that can't be read.
std::vector<fs::path> listing(const fs::path& dir) {
  std::vector<fs::path> out;
  std::error_code ec;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) out.push_back(it->path());
  std::sort(out.begin(), out.end());
  return out;
}

constexpr const char* kNameRule = "its name can have letters, digits, - and _";

bool word_name(const std::string& s) {
  const auto allowed = [](unsigned char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_'; };
  return !s.empty() && s.size() <= 64 && std::all_of(s.begin(), s.end(), allowed);
}

struct Source {
  const Value& manifest;
  const std::string& cwd;
  std::vector<std::string>& warnings;  // what is left out
  std::string& error;                  // why the plugin can't be used at all

  void warn(const Plugin& p, const std::string& what) const { warnings.push_back("plugin " + p.name + ": " + what); }
};

// A stdio server's files can be named relative to the plugin's folder.
void run_from_plugin(McpServerConfig& s, const fs::path& home, const std::string& project) {
  const auto in_home = [&home](const std::string& path) { return (home / path).lexically_normal().string(); };
  s.cwd = in_home(s.cwd);
  const bool relative_program = s.command.find('/') != std::string::npos && s.command.front() != '/' && s.command.front() != '~';
  if (relative_program) s.command = in_home(s.command);
  s.env.emplace_back("SERANE_PROJECT_DIR", project);
}

void load_servers(const Source& from, Plugin& p) {
  const Value* servers = from.manifest.find("mcpServers");
  if (!servers) return;
  std::string error;
  p.servers = parse_mcp_config(Value(Object{{"mcpServers", *servers}}).dump(), p.dir + "/plugin.json", error);
  if (!error.empty()) from.warn(p, error);
  for (McpServerConfig& s : p.servers) {
    if (s.name != p.name) s.name = p.name + "-" + s.name;
    s.plugin = true;
    if (s.type == "stdio") run_from_plugin(s, p.dir, from.cwd);
  }
}

// The skill folders in `folder`. A SKILL.md that resolves to somewhere outside `inside` is left alone.
void read_skills(const fs::path& folder, const std::string& inside, std::vector<Skill>& out, std::vector<std::string>& warnings,
                 const std::string& about) {
  for (const fs::path& dir : listing(folder)) {
    const std::string path = own_file(dir / "SKILL.md", inside);
    if (path.empty()) continue;
    std::string text, error;
    if (!read_all(path, text, error)) {
      warnings.push_back(about + error);
      continue;
    }
    const FrontMatter head = parse_front_matter(text);
    Skill skill{head.get("name"), head.get("description"), path};
    if (skill.name.empty()) skill.name = dir.filename().string();
    if (word_name(skill.name) && !skill.description.empty()) out.push_back(std::move(skill));
    else warnings.push_back(about + "skipped " + path + ": it needs a description, and a name of letters, digits, - and _");
  }
}

void load_skills(const Source& from, Plugin& p) {
  read_skills(fs::path(p.dir) / "skills", p.dir, p.skills, from.warnings, "plugin " + p.name + ": ");
}

// The yes is to these files as they read now: a skill added or edited later (a git pull) is asked about again.
std::string skills_digest(const std::vector<Skill>& skills) {
  std::string all;
  for (const Skill& s : skills)
    for (const std::string& part : {s.path, read_text_or_empty(s.path)}) all += std::to_string(part.size()) + ":" + part;
  return hex_encode(sha256(all));
}

// The skills in the user's folders and, once they are trusted, the project's. The first of a name counts.
std::vector<Skill> folder_skills(const std::string& cwd, const PluginOptions& options, std::vector<std::string>& warnings) {
  std::vector<Skill> user, project, out;
  std::error_code ec;
  const std::string real_cwd = fs::canonical(cwd, ec).string();
  for (const char* name : {"/.serane/skills", "/.agents/skills"}) {
    const std::string mine = expand_home("~") + name, theirs = cwd + name;
    read_skills(mine, "/", user, warnings, "skills: ");
    if (!real_cwd.empty() && !fs::equivalent(mine, theirs, ec) && !fs::equivalent(expand_home("~"), cwd, ec))
      read_skills(theirs, real_cwd, project, warnings, "skills: ");
  }
  if (const std::string kind = "skills:" + skills_digest(project); !project.empty() && !project_trusted(cwd, kind)) {
    if (!options.trust_skills) warnings.push_back("skipping the project's skills: not trusted yet, or changed since");
    if (options.trust_skills && options.trust_skills(project)) trust_project(cwd, kind);
    else project.clear();
  }
  const auto add = [&out](Skill& skill) {
    const bool taken = std::any_of(out.begin(), out.end(), [&](const Skill& s) { return s.name == skill.name; });
    if (!taken) out.push_back(std::move(skill));
  };
  for (Skill& s : user) add(s);
  for (Skill& s : project) {
    s.project = true;
    add(s);
  }
  return out;
}

// One commands/*.md file. Returns why it is left out, or "".
std::string add_markdown_command(const fs::path& file, Plugin& p) {
  const std::string path = own_file(file, p.dir), name = file.stem().string();
  if (path.empty() || !word_name(name)) return "skipped " + file.string() + ": " + kNameRule;
  std::string text, error;
  if (!read_all(path, text, error)) return error;
  FrontMatter head = parse_front_matter(text);
  if (head.body.find_first_not_of(" \t\r\n") == std::string::npos) return "skipped " + path + ": it is empty";
  p.commands.push_back({"/" + name, head.get("description"), std::move(head.body), "", "", ""});
  return "";
}

void load_commands(const Source& from, Plugin& p) {
  for (const fs::path& file : listing(fs::path(p.dir) / "commands")) {
    if (file.extension() != ".md") continue;
    if (const std::string problem = add_markdown_command(file, p); !problem.empty()) from.warn(p, problem);
  }
}

// The stdio server `wanted` names, by its own name or without the plugin's; with no name, the only server.
const McpServerConfig* answering_server(const Plugin& p, const std::string& wanted) {
  const std::string full = wanted == p.name ? wanted : p.name + "-" + wanted;
  const McpServerConfig* found = nullptr;
  for (const McpServerConfig& s : p.servers) {
    const bool meant = wanted.empty() ? p.servers.size() == 1 : s.name == full;
    if (meant && s.type == "stdio") found = &s;
  }
  return found;
}

// "commands": [{"name", "description", "server"}], which a server answers.
void load_answered_commands(const Source& from, Plugin& p) {  // after its servers
  const Value* list = from.manifest.find("commands");
  if (!list) return;
  if (!list->is_array()) from.warn(p, "\"commands\" must be an array");
  for (const Value& v : list->items()) {
    const std::string& name = v["name"].as_str();
    if (!word_name(name)) {
      from.warn(p, std::string("skipped a command: ") + kNameRule);
    } else if (const McpServerConfig* server = answering_server(p, v["server"].as_str())) {
      p.commands.push_back({"/" + name, v["description"].as_str(), "", name, server->name, server->source});
    } else {
      from.warn(p, "skipped /" + name + ": \"server\" must name one of its MCP servers that has a command");
    }
  }
}

void load_hooks(const Source& from, Plugin& p) {  // after its servers
  if (const Value* hooks = from.manifest.find("hooks"); hooks && !parse_hooks(*hooks, p.name, p.servers, p.hooks, from.error))
    from.error = p.dir + "/plugin.json: " + from.error;
}

constexpr void (*kLoaders[])(const Source&, Plugin&) = {load_servers, load_skills, load_commands, load_answered_commands, load_hooks};

// An approval is a digest of the plugin's location and contents, one per line.
std::string approval_line(const Plugin& p, const std::string& digest) { return hex_encode(sha256(p.dir + '\0' + digest)); }
std::string approvals_file() { return expand_home("~/.serane/trusted-plugins"); }

bool approved(const std::string& line) {
  std::ifstream in(approvals_file());
  for (std::string l; std::getline(in, l);)
    if (l == line) return true;
  return false;
}

void remember_approval(const std::string& line) {
  std::error_code ec;
  fs::create_directories(fs::path(approvals_file()).parent_path(), ec);
  std::ofstream(approvals_file(), std::ios::app) << line << "\n";
}

// The digest of a plugin folder's contents, built up one file at a time.
class TreeDigest {
 public:
  explicit TreeDigest(const fs::path& root) : root_(root) {}

  // Takes one file or link into the digest. Returns why there can't be a digest, or "".
  std::string add(const fs::path& file) {
    const std::string name = file.lexically_relative(root_).string();
    struct stat st {};
    if (lstat(file.c_str(), &st) != 0) return "can't read " + name;
    if (S_ISLNK(st.st_mode)) return add_link(file, name);
    if (!S_ISREG(st.st_mode)) return name + " is not a regular file";
    return add_file(file, name, st.st_mode & 0111);
  }

  std::string hex() { return hex_encode(sum_.finish()); }

 private:
  // Every part goes with its length, so different files can't add up to the same bytes.
  void part(const std::string& s) { sum_.update(std::to_string(s.size()) + ":" + s); }

  std::string add_link(const fs::path& file, const std::string& name) {
    std::error_code ec;
    const fs::path target = fs::read_symlink(file, ec), real = fs::canonical(file, ec);
    if (ec || !path_inside(real, root_)) return name + " is a link that leads out of the plugin, or nowhere";
    part("link"), part(name), part(target.string());
    return "";
  }

  std::string add_file(const fs::path& file, const std::string& name, bool program) {
    std::ifstream in(file, std::ios::binary);
    Sha256 content;
    std::string chunk(1 << 16, '\0');
    while (in && total_ <= kMaxBytes) {
      in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
      const auto got = static_cast<size_t>(in.gcount());
      content.update(std::string_view(chunk).substr(0, got));
      total_ += got;
    }
    if (total_ > kMaxBytes) return "it is larger than " + std::to_string(kMaxBytes >> 20) + " MB";
    if (!in.eof()) return "can't read " + name;
    part(program ? "program" : "file"), part(name), part(content.finish());
    return "";
  }

  const fs::path& root_;
  Sha256 sum_;
  uintmax_t total_ = 0;
};

// Everything in the folder that isn't a folder, in order.
bool plugin_files(const fs::path& root, std::vector<fs::path>& files, std::error_code& ec, std::string& error) {
  for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
    if (it->symlink_status(ec).type() != fs::file_type::directory) files.push_back(it->path());
    if (files.size() > kMaxFiles) {
      error = "it has more than " + std::to_string(kMaxFiles) + " files";
      return false;
    }
  }
  std::sort(files.begin(), files.end());
  return !ec;
}

// The plugins found so far, taking one folder at a time.
class Discovery {
 public:
  Discovery(const std::string& cwd, const PluginOptions& options, std::vector<std::string>& warnings)
      : cwd_(cwd), options_(options), warnings_(warnings) {}

  void consider(const fs::path& dir, bool is_project) {
    const std::string folder = dir.filename().string();
    std::error_code ec;
    if (folder[0] == '.' || !fs::is_directory(dir, ec)) return;
    const auto skip = [&](const std::string& why) { warnings_.push_back("skipped plugin " + folder + ": " + why); };
    Plugin p;
    p.project = is_project;
    std::string error, digest;
    std::vector<std::string> about;  // said only if the plugin is used
    if (is_project) digest = plugin_digest(dir.string(), error);  // before reading it, so what is read was approved
    if (!error.empty() || !read_plugin(dir.string(), cwd_, p, error, about)) return skip(error);
    if (p.name != folder) return skip("its folder must have its name, " + p.name);
    if (have(p.name)) {
      warnings_.push_back("skipped the project's plugin " + p.name + ": you have one with that name");
      return;
    }
    if (is_project && !allowed(p, digest)) return;
    warnings_.insert(warnings_.end(), about.begin(), about.end());
    for (PluginCommand& c : p.commands) claim(p, c);
    found_.push_back(std::move(p));
  }

  std::vector<Plugin>& found() { return found_; }

 private:
  bool have(const std::string& name) const {
    return std::any_of(found_.begin(), found_.end(), [&](const Plugin& other) { return other.name == name; });
  }

  // Whether the user has approved this project plugin as it is, or does so now.
  bool allowed(const Plugin& p, const std::string& digest) {
    const std::string line = approval_line(p, digest);
    if (approved(line)) return true;
    if (!options_.approve) {
      warnings_.push_back("skipped plugin " + p.name + ": it is new or has changed, and you haven't approved it");
      return false;
    }
    if (!options_.approve(p)) return false;
    remember_approval(line);
    return true;
  }

  // Gives a command the plugin's prefix if its name is taken.
  void claim(const Plugin& p, PluginCommand& c) {
    const bool taken = (options_.taken && options_.taken(c.name)) || std::count(commands_.begin(), commands_.end(), c.name);
    if (taken) c.name = "/" + p.name + ":" + c.name.substr(1);
    commands_.push_back(c.name);
  }

  const std::string& cwd_;
  const PluginOptions& options_;
  std::vector<std::string>& warnings_;
  std::vector<Plugin> found_;
  std::vector<std::string> commands_;
};

}  // namespace

bool valid_plugin_name(const std::string& name) {
  return !name.empty() && name.size() <= 40 && name[0] != '-' && name.back() != '-' &&
         name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") == name.npos;
}

std::string user_plugin_dir() { return expand_home("~/.serane/plugins"); }

std::string plugin_digest(const std::string& dir, std::string& error) {
  std::error_code ec;
  const fs::path root = fs::canonical(dir, ec);
  std::vector<fs::path> files;
  if (!ec && !plugin_files(root, files, ec, error) && !ec) return "";  // too many files
  if (ec) {
    error = "can't read " + dir + ": " + ec.message();
    return "";
  }
  TreeDigest digest(root);
  for (const fs::path& file : files) {
    error = digest.add(file);
    if (!error.empty()) return "";
  }
  return digest.hex();
}

bool read_plugin(const std::string& dir, const std::string& cwd, Plugin& out, std::string& error,
                 std::vector<std::string>& warnings) {
  std::error_code ec;
  out.dir = fs::canonical(dir, ec).string();
  const std::string path = ec ? "" : own_file(fs::path(out.dir) / "plugin.json", out.dir);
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
  Discovery discovery(cwd, options, warnings);
  std::error_code ec;
  const std::string user = user_plugin_dir(), project = cwd + "/.serane/plugins";
  const bool same = fs::equivalent(user, project, ec);
  if (options.plugins) {
    for (const fs::path& dir : listing(user)) discovery.consider(dir, false);
    if (!same)
      for (const fs::path& dir : listing(project)) discovery.consider(dir, true);
  }
  std::vector<Plugin>& found = discovery.found();
  std::vector<Skill> skills;
  if (options.skills) skills = folder_skills(cwd, options, warnings);
  if (found.empty() && skills.empty()) return nullptr;
  return std::make_shared<const PluginSet>(std::move(found), std::move(skills));
}

bool PluginSet::in_skill(const std::string& path) const {
  std::error_code ec;
  const fs::path real = fs::canonical(path, ec);
  if (ec) return false;
  // A project's own skills are read like its other files.
  for (const Skill& s : skills())
    if (!s.project && path_inside(real, fs::path(s.path).parent_path())) return true;
  return false;
}

}  // namespace ax
