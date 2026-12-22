#include "credentials.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <mutex>

#include "file_io.hpp"
#include "json.hpp"
#include "rpc.hpp"

namespace ax {

namespace {
std::mutex mu;  // child agents read keys from threads of their own

std::string keys_dir() { return expand_home("~/.pikachu"); }
std::string keys_path() { return keys_dir() + "/keys.json"; }
}  // namespace

std::string saved_key(const std::string& variable) {
  if (variable.empty()) return "";
  std::lock_guard<std::mutex> g(mu);
  std::string text;
  json::Value keys;
  if (!current_text(keys_path(), text) || !json::try_parse(text, keys)) return "";
  return keys[variable].as_str();
}

bool save_key(const std::string& variable, const std::string& key, std::string& error) {
  std::lock_guard<std::mutex> g(mu);
  const std::string path = keys_path();
  if (path[0] != '/') { error = "there is no home folder to keep it in"; return false; }
  json::Object kept;
  std::string text;
  json::Value keys;
  if (current_text(path, text) && !text.empty()) {
    if (!json::try_parse(text, keys) || !keys.is_object()) { error = path + " isn't valid JSON"; return false; }
    for (const auto& [name, value] : keys.members())
      if (name != variable) kept.emplace_back(name, value);
  }
  if (!key.empty()) kept.emplace_back(variable, key);
  mkdir(keys_dir().c_str(), 0700);
  // Private from the start: write_all() keeps the permissions of a file that exists.
  const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (fd < 0 || fchmod(fd, 0600) != 0) {
    error = "cannot write " + path + ": " + std::strerror(errno);
    if (fd >= 0) close(fd);
    return false;
  }
  close(fd);
  return write_all(path, json::Value(std::move(kept)).dump() + "\n", error);
}

}  // namespace ax
