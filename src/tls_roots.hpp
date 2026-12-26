#pragma once

#include <curl/curl.h>

namespace ax {

// Points a curl handle at the trusted root certificates; call it after curl_easy_reset. Only the static
// build (SERANE_STATIC) needs this, as a system libcurl knows its distribution's bundle. It uses
// $SSL_CERT_FILE, $SSL_CERT_DIR or the first bundle in the usual Linux places, else (a bare container)
// the Mozilla bundle built into it.
void apply_tls_roots(CURL* curl);

}  // namespace ax
