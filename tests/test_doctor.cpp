// `serane doctor`: checks, JSON shape, exit codes, and that no key value ever appears.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

#include "doctor.hpp"
#include "json.hpp"
#include "pixel_terminal.hpp"

using namespace ax;
namespace fs = std::filesystem;

namespace {
int failures = 0;
#define CHECK(c)                                                          \
  do {                                                                    \
    if (!(c)) {                                                           \
      std::fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #c); \
      ++failures;                                                         \
    }                                                                     \
  } while (0)

const DoctorCheck* find(const std::vector<DoctorCheck>& checks, const std::string& id) {
  for (const auto& c : checks)
    if (c.id == id) return &c;
  return nullptr;
}
}  // namespace

int main() {
  // Under the working directory, not /tmp: undo.disk checks free space where ~/.serane would live.
  const fs::path root = fs::current_path() / ("serane-doctor-test-" + std::to_string(getpid()));
  fs::remove_all(root);
  const fs::path home = root / "home", ws = root / "ws";
  fs::create_directories(home / ".serane");
  fs::create_directories(ws);
  setenv("HOME", home.c_str(), 1);
  unsetenv("SERANE_STATE_DIR");
  unsetenv("SERANE_MODELS_FILE");
  const std::string canary = "canary-secret-value-12345";
  setenv("ANTHROPIC_API_KEY", canary.c_str(), 1);
  setenv("EXA_API_KEY", canary.c_str(), 1);
  fs::current_path(ws);

  // Loose permissions are warnings; setgid-style bits above 0777 are not findings.
  fs::permissions(home / ".serane", fs::perms::owner_all | fs::perms::group_read | fs::perms::others_read);
  std::ofstream(home / ".serane/keys.json") << "{}";
  fs::permissions(home / ".serane/keys.json", fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read);

  auto checks = doctor_checks({});
  for (const char* id : {"install.path", "version", "update", "providers", "config.models", "config.permissions",
                         "terminal.pixel", "git", "undo.disk", "mcp.config"})
    CHECK(find(checks, id) != nullptr);
  CHECK(find(checks, "providers")->status == "ok");
  CHECK(find(checks, "providers")->detail.find("anthropic (environment)") != std::string::npos);
  CHECK(find(checks, "config.permissions")->status == "warn");
  CHECK(find(checks, "mcp.config")->status == "info");
  const std::string json = doctor_json(checks);
  CHECK(json.find(canary) == std::string::npos);
  json::Value parsed;
  CHECK(json::try_parse(json, parsed) && parsed["version"].as_str() == SERANE_VERSION);
  CHECK(parsed["checks"].size() == checks.size());
  CHECK(doctor_exit_code(checks, false) == 0);
  CHECK(doctor_exit_code(checks, true) == 1);  // the permissions warning fails under --strict

  // A broken project MCP config fails, without starting any server.
  std::ofstream(ws / ".mcp.json") << "{not json";
  checks = doctor_checks({});
  CHECK(find(checks, "mcp.config")->status == "fail");
  CHECK(doctor_exit_code(checks, false) == 1);
  fs::remove(ws / ".mcp.json");

  // An untrusted project MCP config warns and names the server, never its env values.
  std::ofstream(ws / ".mcp.json")
      << R"({"mcpServers":{"demo":{"command":"true","env":{"TOKEN":")" << canary << R"("}}}})";
  checks = doctor_checks({});
  CHECK(find(checks, "mcp.config")->status == "warn");
  CHECK(find(checks, "mcp.config")->detail.find("demo") != std::string::npos);
  CHECK(doctor_json(checks).find(canary) == std::string::npos);
  fs::remove(ws / ".mcp.json");

  // No provider connected is a failure.
  unsetenv("ANTHROPIC_API_KEY");
  checks = doctor_checks({});
  CHECK(find(checks, "providers")->status == "fail");
  CHECK(doctor_json(checks).find(canary) == std::string::npos);  // EXA canary still set

  // Pixel eligibility is shared with the interface.
  setenv("SERANE_UI", "pixel", 1);
  CHECK(pixel_terminal().eligible);
  setenv("SERANE_UI", "plain", 1);
  CHECK(!pixel_terminal().eligible);
  unsetenv("SERANE_UI");
  setenv("TMUX", "/tmp/tmux", 1);
  CHECK(!pixel_terminal().eligible);
  unsetenv("TMUX");

  fs::remove_all(root);
  if (failures) std::fprintf(stderr, "%d doctor checks failed\n", failures);
  return failures ? 1 : 0;
}
