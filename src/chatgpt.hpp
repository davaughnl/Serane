// "Sign in with ChatGPT": uses the plan's allowance through the OpenAI API, for locally run apps
// (developers.openai.com/siwc/token-sharing-open-source). It doesn't read or share Codex's own
// sign-in. ax registers itself as a public client, and keeps the session in ~/.gx-cli/chatgpt.json,
// readable only by the user.
#pragma once

#include <string>
#include <string_view>

#include "json.hpp"

namespace ax {

// Opens the browser and waits for the user to finish there. Returns a process exit code.
int chatgpt_login();
// Revokes and deletes the session.
int chatgpt_logout();

bool chatgpt_signed_in();
std::string chatgpt_base_url();
// Gives a current access token, refreshing it if it is about to expire or is `rejected`.
bool chatgpt_token(std::string& token, std::string& error, const std::string& rejected);

// For tests.
std::string sha256(std::string_view data);  // raw bytes
std::string base64url(std::string_view data);
bool base64url_decode(std::string_view text, std::string& out);
// Checks an ID token's RS256 signature against a JWKS and its claims, and returns them.
bool check_id_token(const std::string& token, const json::Value& jwks, const std::string& issuer,
                    const std::string& client_id, const std::string& nonce, int64_t now, json::Value& claims,
                    std::string& error);

}  // namespace ax
