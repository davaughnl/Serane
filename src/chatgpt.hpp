// "Sign in with ChatGPT": uses the plan's allowance through the OpenAI API, for locally run apps
// (developers.openai.com/siwc/token-sharing-open-source). It doesn't read or share Codex's own
// sign-in. serane registers itself as a public client, and keeps the session in ~/.serane/chatgpt.json,
// readable only by the user.
#pragma once

#include <functional>
#include <string>
#include <string_view>

#include "json.hpp"

namespace ax {

// Opens the browser and waits for the user to finish there, or for g_cancel. show_url gets the page's address, in case it
// doesn't open. `done` says what happened, and `why` why it failed.
bool chatgpt_sign_in(const std::function<void(const std::string& url)>& show_url, std::string& done, std::string& why);
// Revokes and deletes the session. False if OpenAI didn't confirm it, or it couldn't be deleted (`why`).
bool chatgpt_sign_out(std::string& done, std::string& why);
// The same as commands, which print, and return a process exit code.
int chatgpt_login();
int chatgpt_logout();

bool chatgpt_signed_in();
std::string chatgpt_base_url();
// Gives a current access token, refreshing it if it is about to expire or is `rejected`.
bool chatgpt_token(std::string& token, std::string& error, const std::string& rejected);

// For tests.
std::string base64url(std::string_view data);
bool base64url_decode(std::string_view text, std::string& out);
// Checks an ID token's RS256 signature against a JWKS and its claims, and returns them.
bool check_id_token(const std::string& token, const json::Value& jwks, const std::string& issuer,
                    const std::string& client_id, const std::string& nonce, int64_t now, json::Value& claims,
                    std::string& error);

}  // namespace ax
