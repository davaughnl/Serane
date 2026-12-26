#include "browser_helper.hpp"

#include "fetch_playwright.hpp"
#include "file_io.hpp"
#include "provider.hpp"
#include "rpc.hpp"
#include "update.hpp"

namespace ax {
namespace fs = std::filesystem;

namespace {
constexpr long kDownloadMs = 5 * 60'000;

bool present(const fs::path& path) {
  std::error_code ec;
  return fs::exists(path, ec);
}

// Downloads Playwright from this version's release into `folder`. Returns why it couldn't, or "".
std::string fetch(const fs::path& folder, const std::atomic<bool>* cancel) {
  static const std::atomic<bool> never{false};
  return run_step({"/bin/sh", "-c", kFetchPlaywright},
                  {{"SERANE_RELEASES", releases_url()}, {"SERANE_VERSION", SERANE_VERSION}, {"SERANE_PLAYWRIGHT", folder.string()}},
                  cancel ? *cancel : never, kDownloadMs);
}
}  // namespace

fs::path helper_root() {
  std::error_code ec;
  const fs::path folder = fs::canonical(own_path(), ec).parent_path();
  if (ec) return {};
  const bool in_build = folder == fs::path(SERANE_BUILD_DIR);
  return in_build ? folder / "automation" : folder.parent_path() / "libexec" / "serane";
}

std::string find_playwright(const fs::path& root, const std::function<void()>& downloading, const std::atomic<bool>* cancel,
                            std::string& error) {
  const fs::path bundled = root / "node_modules" / "playwright-core" / "index.mjs";
  if (present(bundled)) return bundled.string();
  // Named by Playwright's version rather than serane's, so updating serane doesn't download it again.
  const fs::path folder = expand_home("~/.serane/playwright-" SERANE_PLAYWRIGHT_VERSION);
  const fs::path module = folder / "index.mjs";
  if (present(module)) return module.string();
  downloading();
  error = fetch(folder, cancel);
  return error.empty() ? module.string() : "";
}

}  // namespace ax
