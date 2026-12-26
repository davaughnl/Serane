#include "credentials.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <iterator>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

#include "file_io.hpp"
#include "json.hpp"
#include "rpc.hpp"

namespace ax {
namespace {

std::mutex mu;  // child agents read keys from threads of their own

std::string keys_dir() { return expand_home("~/.serane"); }
std::string keys_path() { return keys_dir() + "/keys.json"; }

// The saved keys. A missing or empty file has none; null if it holds something else.
std::optional<json::Value> read_keys(const std::string& path) {
  std::string text;
  if (!current_text(path, text) || text.empty()) return json::Value(json::Object{});
  json::Value keys;
  if (!json::try_parse(text, keys) || !keys.is_object()) return std::nullopt;
  return keys;
}

// Private from the start: write_all() keeps the permissions of a file that exists.
bool make_private(const std::string& path, std::string& error) {
  mkdir(keys_dir().c_str(), 0700);
  const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
  const bool done = fd >= 0 && fchmod(fd, 0600) == 0;
  if (!done) error = "cannot write " + path + ": " + std::strerror(errno);
  if (fd >= 0) close(fd);
  return done;
}

}  // namespace

std::string saved_key(const std::string& variable) {
  if (variable.empty()) return "";
  std::lock_guard lock(mu);
  const std::optional<json::Value> keys = read_keys(keys_path());
  return keys ? (*keys)[variable].as_str() : "";
}

bool save_key(const std::string& variable, const std::string& key, std::string& error) {
  std::lock_guard lock(mu);
  const std::string path = keys_path();
  if (path[0] != '/') {
    error = "there is no home folder to keep it in";
    return false;
  }
  const std::optional<json::Value> saved = read_keys(path);
  if (!saved) {
    error = path + " isn't valid JSON";
    return false;
  }
  json::Object kept;
  std::ranges::copy_if(saved->members(), std::back_inserter(kept),
                       [&](const auto& member) { return member.first != variable; });
  if (!key.empty()) kept.emplace_back(variable, key);
  return make_private(path, error) && write_all(path, json::Value(std::move(kept)).dump() + "\n", error);
}

}  // namespace ax
