#include "private_keys.hpp"

#include <algorithm>
#include <cctype>
#include <string_view>
#include <vector>

namespace ax {

namespace {

constexpr std::string_view kRemoved = "[private key removed]";
constexpr std::string_view kOpenSsh = "b3BlbnNzaC1rZXktdjE";  // "openssh-key-v1", in base64

bool base64(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '+' || c == '/' || c == '='; }

// A line, or the part of one between escapes in serialized text.
struct Piece {
  size_t from, to;
};

std::vector<Piece> pieces(std::string_view text) {
  std::vector<Piece> out;
  size_t from = 0;
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] != '\n' && text[i] != '\\') continue;
    if (i > from) out.push_back({from, i});
    if (text[i] == '\\') i += i + 1 < text.size() && text[i + 1] == 'u' ? 5 : 1;
    from = i + 1;
  }
  if (from < text.size()) out.push_back({from, text.size()});
  return out;
}

size_t longest_run(std::string_view s) {
  size_t best = 0, run = 0;
  for (char c : s) best = std::max(best, run = base64(c) ? run + 1 : 0);
  return best;
}

bool marks(std::string_view s, std::string_view edge) {
  return s.find(edge) != s.npos &&
         (s.find("PRIVATE KEY-----") != s.npos || s.find("PRIVATE KEY BLOCK-----") != s.npos);
}

// Where the key begins on a line grep printed from a key file, or npos.
size_t after_key_file(std::string_view s) {
  for (std::string_view name : {"/.ssh/", "id_rsa", "id_dsa", "id_ecdsa", "id_ed25519", ".key", "key.pem"}) {
    const size_t at = s.find(name);
    if (at == s.npos) continue;
    const size_t colon = s.find(':', at + name.size());
    if (colon == s.npos || colon - at > 80 || s.substr(at, colon - at).find(".pub") != s.npos) continue;
    return colon + 1;
  }
  return s.npos;
}

}  // namespace

std::string without_private_keys(std::string text) {
  const std::string_view all = text;
  if (all.find("PRIVATE KEY") == all.npos && all.find(kOpenSsh) == all.npos && all.find(".ssh/") == all.npos &&
      all.find("id_") == all.npos && all.find(".key") == all.npos && all.find("key.pem") == all.npos)
    return text;
  const std::vector<Piece> lines = pieces(all);
  const auto line = [&](size_t i) { return all.substr(lines[i].from, lines[i].to - lines[i].from); };
  std::vector<Piece> hidden;  // the runs to replace
  // Replaces every run of at least `least` in line i from `skip` on.
  const auto hide = [&](size_t i, size_t least, size_t skip = 0) {
    for (size_t at = lines[i].from + skip, end = at; at < lines[i].to; at = end + 1) {
      for (end = at; end < lines[i].to && base64(all[end]); ++end) {}
      if (end - at >= least) hidden.push_back({at, end});
    }
  };
  for (size_t i = 0; i < lines.size(); ++i) {
    const bool openssh = line(i).find(kOpenSsh) != std::string_view::npos;
    if (openssh) hide(i, 32);
    if (openssh || marks(line(i), "BEGIN ")) {
      for (size_t k = i + 1; k < lines.size() && !marks(line(k), "END "); ++k) {
        const std::string_view s = line(k);
        const bool header = s.find("Proc-Type:") != s.npos || s.find("DEK-Info:") != s.npos ||
                            s.find("Version:") != s.npos || s.find("Comment:") != s.npos;
        // The last line of a key may be only a few letters; its line number can stand between it and the end line.
        const bool last = (k + 1 < lines.size() && marks(line(k + 1), "END ")) ||
                          (k + 2 < lines.size() && marks(line(k + 2), "END "));
        if (s.find(kRemoved) != s.npos) continue;  // already done
        if (longest_run(s) >= 32) hide(k, 16);
        else if (last) hide(k, 4);
        else if (!header && s.find_first_not_of(" \t\r0123456789") != s.npos) break;
      }
    } else if (marks(line(i), "END ")) {  // the tail of a key, its first line cut off
      for (size_t k = i; k-- > 0 && !marks(line(k), "BEGIN ") && (longest_run(line(k)) >= 32 || k + 1 == i);)
        hide(k, k + 1 == i ? 4 : 16);
    } else if (const size_t key = after_key_file(line(i)); key != std::string_view::npos) {
      hide(i, 32, key);
    }
  }
  if (hidden.empty()) return text;
  std::sort(hidden.begin(), hidden.end(), [](const Piece& a, const Piece& b) { return a.from < b.from; });
  std::string out;
  size_t done = 0;
  for (const Piece& run : hidden) {
    if (run.from < done) continue;
    out.append(all.substr(done, run.from - done));
    out += kRemoved;
    done = run.to;
  }
  out.append(all.substr(done));
  return out;
}

}  // namespace ax
