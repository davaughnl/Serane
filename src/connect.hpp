// Connecting model providers from inside a session: /login and /logout.
#pragma once

#include <string>

#include "dialog.hpp"

namespace ax {

struct Config;
class Term;

// Lets the user choose a provider (unless `id` names one) and signs in to it or takes its API key. Returns the id of
// the provider to use now, or "" if the user went back.
std::string connect_provider(Dialog& dialog, Term& term, const Config& cfg, const std::string& id = "");
// Forgets a saved key or a ChatGPT sign-in. Returns the provider's id, or "" if nothing was forgotten.
std::string disconnect_provider(Dialog& dialog, Term& term, const std::string& id = "");

}  // namespace ax
