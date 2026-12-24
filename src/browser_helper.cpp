#include "browser_helper.hpp"

#include "fetch_playwright.hpp"
#include "file_io.hpp"
#include "provider.hpp"
#include "rpc.hpp"
#include "update.hpp"

namespace ax {
namespace fs = std::filesystem;

namespace {
constexpr long kDownloadTimeout = 5 * 60'000;
}

fs::path helper_root() {
  std::error_code ec;
  const auto executable = fs::canonical(own_path(), ec);
  if (ec) return {};
  if (executable.parent_path() == fs::path(SERANE_BUILD_DIR)) return executable.parent_path() / "automation";
  return executable.parent_path().parent_path() / "libexec" / "serane";
}

std::string find_playwright(const fs::path& root, const std::function<void()>& downloading, const std::atomic<bool>* cancel,
                            std::string& error) {
  std::error_code ec;
  const fs::path built = root / "node_modules" / "playwright-core" / "index.mjs";
  if (fs::exists(built, ec)) return built.string();
  // By Playwright's version rather than serane's, so an update of serane doesn't download it again.
  const fs::path folder = expand_home("~/.serane/playwright-" SERANE_PLAYWRIGHT_VERSION);
  const fs::path module = folder / "index.mjs";
  if (fs::exists(module, ec)) return module.string();
  downloading();
  static const std::atomic<bool> never{false};
  error = run_step({"/bin/sh", "-c", kFetchPlaywright},
                   {{"SERANE_RELEASES", releases_url()}, {"SERANE_VERSION", SERANE_VERSION}, {"SERANE_PLAYWRIGHT", folder.string()}},
                   cancel ? *cancel : never, kDownloadTimeout);
  return error.empty() ? module.string() : "";
}

}  // namespace ax
