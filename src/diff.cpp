// Line diffs, as approvals show them.
#include "diff.hpp"

#include <fcntl.h>
#include <glob.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#ifdef __APPLE__
#include <copyfile.h>
#else
#include <sys/xattr.h>
#endif
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <map>
#include <random>
#include <set>
#include <vector>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace fs = std::filesystem;

namespace ax {

std::vector<DiffLine> line_diff(const std::string& before, const std::string& after) {
  auto split = [](const std::string& s) {
    std::vector<std::string> v;
    for (size_t pos = 0; pos < s.size();) {
      size_t nl = s.find('\n', pos);
      if (nl == std::string::npos) nl = s.size();
      v.push_back(s.substr(pos, nl - pos));
      pos = nl + 1;
    }
    return v;
  };
  const std::vector<std::string> a = split(before), b = split(after);
  size_t pre = 0, suf = 0;
  while (pre < a.size() && pre < b.size() && a[pre] == b[pre]) ++pre;
  while (suf < a.size() - pre && suf < b.size() - pre && a[a.size() - 1 - suf] == b[b.size() - 1 - suf]) ++suf;

  constexpr size_t kContext = 3;
  std::vector<DiffLine> out;
  if (pre + suf < a.size() || pre + suf < b.size()) {
    for (size_t i = pre - std::min(pre, kContext); i < pre; ++i) out.push_back({' ', a[i]});
    for (size_t i = pre; i < a.size() - suf; ++i) out.push_back({'-', a[i]});
    for (size_t i = pre; i < b.size() - suf; ++i) out.push_back({'+', b[i]});
    for (size_t i = a.size() - suf; i < a.size() && i < a.size() - suf + kContext; ++i) out.push_back({' ', a[i]});
  }
  const bool nl_before = !before.empty() && before.back() == '\n', nl_after = !after.empty() && after.back() == '\n';
  if (!before.empty() && !after.empty() && nl_before != nl_after)
    out.push_back({'~', nl_after ? "(adds a newline at the end)" : "(removes the newline at the end)"});
  if (out.empty()) out.push_back({'~', "(no changes)"});
  return out;
}


}  // namespace ax
