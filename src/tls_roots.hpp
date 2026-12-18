#pragma once

#include <curl/curl.h>

namespace ax {

// Tells a curl handle where the trusted root certificates are. A system libcurl already knows its
// distribution's bundle, so this does nothing there. The static build (PIKACHU_STATIC) has no compiled-in
// path: it uses $SSL_CERT_FILE, $SSL_CERT_DIR, or the first bundle found at the usual Linux locations, and
// the Mozilla bundle it was built with when there is none (a bare container). Call it after curl_easy_reset.
void apply_tls_roots(CURL* curl);

}  // namespace ax
