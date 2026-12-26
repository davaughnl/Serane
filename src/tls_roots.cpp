#include "tls_roots.hpp"

#ifdef SERANE_EMBEDDED_CA
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>

namespace ax::embedded {
extern const unsigned char kCaBundle[];
extern const std::size_t kCaBundleSize;
}  // namespace ax::embedded

namespace ax {
namespace {

namespace fs = std::filesystem;

// Where to tell curl to find the roots: a bundle file, a folder of certificates, or neither for the embedded bundle.
struct Roots {
  CURLoption option = CURLOPT_CAINFO_BLOB;
  std::string path;
};

// The variables OpenSSL and curl honour, in the order they are tried. These come before each distribution's bundle.
struct Variable {
  const char* name;
  CURLoption option;
};
constexpr Variable kVariables[] = {
    {"SSL_CERT_FILE", CURLOPT_CAINFO}, {"CURL_CA_BUNDLE", CURLOPT_CAINFO}, {"SSL_CERT_DIR", CURLOPT_CAPATH}};

constexpr const char* kBundles[] = {
    "/etc/ssl/certs/ca-certificates.crt",                 // Debian, Ubuntu, Alpine, Arch, Gentoo
    "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",  // Fedora, RHEL, Amazon Linux
    "/etc/pki/tls/certs/ca-bundle.crt",                   // older RHEL, CentOS
    "/etc/ssl/ca-bundle.pem",                             // openSUSE
    "/etc/ssl/cert.pem",                                  // Alpine, Void
};

// Whether `path` is there, as what `option` takes. A null one (an unset variable) isn't.
bool usable(const char* path, CURLoption option) {
  std::error_code ec;
  if (!path) return false;
  return option == CURLOPT_CAPATH ? fs::is_directory(path, ec) : fs::is_regular_file(path, ec);
}

Roots find_roots() {
  for (const Variable& v : kVariables)
    if (const char* path = std::getenv(v.name); usable(path, v.option)) return {v.option, path};
  for (const char* path : kBundles)
    if (usable(path, CURLOPT_CAINFO)) return {CURLOPT_CAINFO, path};
  return {};
}

}  // namespace

void apply_tls_roots(CURL* curl) {
  static const Roots roots = find_roots();
  if (roots.option != CURLOPT_CAINFO_BLOB) {
    curl_easy_setopt(curl, roots.option, roots.path.c_str());
    return;
  }
  curl_blob blob{const_cast<unsigned char*>(embedded::kCaBundle), embedded::kCaBundleSize, CURL_BLOB_NOCOPY};
  curl_easy_setopt(curl, CURLOPT_CAINFO_BLOB, &blob);
}

}  // namespace ax
#else
namespace ax {
void apply_tls_roots(CURL*) {}
}  // namespace ax
#endif
