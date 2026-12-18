#include "tls_roots.hpp"

#ifdef PIKACHU_EMBEDDED_CA
#include <sys/stat.h>

#include <cstddef>
#include <cstdlib>
#include <string>

namespace ax::embedded {
extern const unsigned char kCaBundle[];
extern const std::size_t kCaBundleSize;
}  // namespace ax::embedded
#endif

namespace ax {

#ifdef PIKACHU_EMBEDDED_CA
namespace {

struct Roots {
  std::string file, dir;  // both empty: the embedded bundle
};

bool is_file(const char* p) {
  struct stat st {};
  return p && *p && stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

bool is_dir(const char* p) {
  struct stat st {};
  return p && *p && stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

Roots find_roots() {
  Roots r;
  // The variables OpenSSL and curl honour, then each distribution's bundle.
  for (const char* var : {"SSL_CERT_FILE", "CURL_CA_BUNDLE"})
    if (const char* v = std::getenv(var); is_file(v)) return {v, ""};
  if (const char* v = std::getenv("SSL_CERT_DIR"); is_dir(v)) return {"", v};
  for (const char* p : {"/etc/ssl/certs/ca-certificates.crt",                // Debian, Ubuntu, Alpine, Arch, Gentoo
                        "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",  // Fedora, RHEL, Amazon Linux
                        "/etc/pki/tls/certs/ca-bundle.crt",                   // older RHEL, CentOS
                        "/etc/ssl/ca-bundle.pem",                             // openSUSE
                        "/etc/ssl/cert.pem"})                                 // Alpine, Void
    if (is_file(p)) return {p, ""};
  return r;
}

}  // namespace
#endif

void apply_tls_roots(CURL* curl) {
#ifdef PIKACHU_EMBEDDED_CA
  static const Roots roots = find_roots();
  if (!roots.file.empty()) {
    curl_easy_setopt(curl, CURLOPT_CAINFO, roots.file.c_str());
  } else if (!roots.dir.empty()) {
    curl_easy_setopt(curl, CURLOPT_CAPATH, roots.dir.c_str());
  } else {
    curl_blob blob{const_cast<unsigned char*>(embedded::kCaBundle), embedded::kCaBundleSize, CURL_BLOB_NOCOPY};
    curl_easy_setopt(curl, CURLOPT_CAINFO_BLOB, &blob);
  }
#else
  (void)curl;
#endif
}

}  // namespace ax
