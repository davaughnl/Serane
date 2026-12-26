#include "tls_roots.hpp"

#ifdef SERANE_EMBEDDED_CA
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <initializer_list>
#include <string>
#include <system_error>

namespace ax::embedded {
extern const unsigned char kCaBundle[];
extern const std::size_t kCaBundleSize;
}  // namespace ax::embedded

namespace ax {
namespace {

struct Roots {
  std::string file, dir;  // both empty: the embedded bundle
};

// The first of `paths` that is a file, or "". A null one (an unset variable) is passed over.
std::string first_file(std::initializer_list<const char*> paths) {
  std::error_code ec;
  for (const char* p : paths)
    if (p && std::filesystem::is_regular_file(p, ec)) return p;
  return "";
}

Roots find_roots() {
  // The variables OpenSSL and curl honour come before each distribution's bundle.
  if (std::string file = first_file({std::getenv("SSL_CERT_FILE"), std::getenv("CURL_CA_BUNDLE")}); !file.empty())
    return {file, ""};
  std::error_code ec;
  if (const char* dir = std::getenv("SSL_CERT_DIR"); dir && std::filesystem::is_directory(dir, ec)) return {"", dir};
  return {first_file({"/etc/ssl/certs/ca-certificates.crt",                // Debian, Ubuntu, Alpine, Arch, Gentoo
                      "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",  // Fedora, RHEL, Amazon Linux
                      "/etc/pki/tls/certs/ca-bundle.crt",                   // older RHEL, CentOS
                      "/etc/ssl/ca-bundle.pem",                             // openSUSE
                      "/etc/ssl/cert.pem"}),                                // Alpine, Void
          ""};
}

}  // namespace

void apply_tls_roots(CURL* curl) {
  static const Roots roots = find_roots();
  if (!roots.file.empty()) {
    curl_easy_setopt(curl, CURLOPT_CAINFO, roots.file.c_str());
  } else if (!roots.dir.empty()) {
    curl_easy_setopt(curl, CURLOPT_CAPATH, roots.dir.c_str());
  } else {
    curl_blob blob{const_cast<unsigned char*>(embedded::kCaBundle), embedded::kCaBundleSize, CURL_BLOB_NOCOPY};
    curl_easy_setopt(curl, CURLOPT_CAINFO_BLOB, &blob);
  }
}

}  // namespace ax
#else
namespace ax {
void apply_tls_roots(CURL*) {}
}  // namespace ax
#endif
