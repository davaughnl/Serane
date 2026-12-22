// Where the bundled helpers are, and Playwright, which browser control needs and the main download leaves out.
#pragma once

#include <atomic>
#include <filesystem>
#include <functional>
#include <string>

namespace ax {

// The folder with browser.mjs and pikachu-computer: beside the program, or in the build folder. Empty if unknown.
std::filesystem::path helper_root();

// Playwright's module: the one in `root` (from npm), else the one in ~/.pikachu, which is downloaded from this
// version's release the first time, after `downloading` is called. "" on failure, with `error` set.
std::string find_playwright(const std::filesystem::path& root, const std::function<void()>& downloading,
                            const std::atomic<bool>* cancel, std::string& error);

}  // namespace ax
