#include "connect.hpp"

#include <cstdlib>
#include <functional>

#include "agent.hpp"
#include "chatgpt.hpp"
#include "credentials.hpp"
#include "provider.hpp"
#include "term_ui.hpp"
#include "web.hpp"

namespace ax {

namespace {

std::string how(const Provider& p) {
  switch (connection(p)) {
    case Connection::Browser: return "✓ signed in";
    case Connection::SavedKey: return "✓ connected with a saved key";
    case Connection::Environment: return "✓ connected with $" + p.key_env;
    case Connection::NotNeeded: return "✓ needs no key";
    case Connection::None: break;
  }
  return p.id == "chatgpt" ? "sign in with your browser" : "API key";
}

bool forget(const Provider& p, Term& term) {
  std::string done, why;
  if (p.id == "chatgpt") {
    chatgpt_sign_out(done, why);
    term.out(done);
  } else if (save_key(p.key_env, "", why)) {
    term.out("forgot the key for " + p.label + "\n");
  }
  if (!why.empty()) term.styled(ansi::red, visible(why) + "\n");
  return why.empty();
}

bool sign_in(Dialog& dialog, Term& term) {
  std::string done, why;
  const bool ok = chatgpt_sign_in(
      [&](const std::string& url) {
        term.out("Continue in your browser. If it doesn't open, go to:\n" + url + "\n");
        dialog.busy("Waiting for you to sign in to ChatGPT", "in your browser");
      },
      done, why);
  if (ok) term.out(done);
  else term.styled(ansi::yellow, (g_cancel.load() ? "sign-in cancelled" : visible(why)) + "\n");
  g_cancel.store(false);
  return ok;
}

// Asks for a key until `accepts` takes one, and saves it. `accepts` returns whether to keep the key; it may still say
// in `error` why it couldn't be checked.
bool ask_key(Dialog& dialog, Term& term, const std::string& label, const std::string& key_env,
             const std::function<bool(const std::string& key, std::string& error)>& accepts) {
  std::string problem;
  for (;;) {
    Question q;
    q.title = label + " API key";
    q.subtitle = !problem.empty() ? problem : "Kept in ~/.pikachu/keys.json, readable only by you. The model and its commands don't get it.";
    q.placeholder = "paste the key";
    q.secret = true;
    const std::optional<std::string> key = dialog.ask(q);
    if (!key) return false;
    if (key->find_first_of(" \t\r\n") != std::string::npos) {
      problem = "That has spaces in it, so it isn't a key. Try again.";
      continue;
    }
    dialog.busy("Checking the key", label);
    std::string error;
    if (!accepts(*key, error)) {
      if (g_cancel.exchange(false)) return false;
      problem = label + " didn't accept it (" + error.substr(0, 120) + "). Try again.";
      continue;
    }
    std::string why;
    if (!save_key(key_env, *key, why)) {
      term.styled(ansi::red, "couldn't save the key: " + visible(why) + "\n");
      return false;
    }
    term.styled(ansi::green, "connected " + label + "\n");
    if (!error.empty()) term.styled(ansi::yellow, "the key isn't checked yet: " + visible(error) + "\n");
    return true;
  }
}

// Web search isn't a model provider, but its key is kept and entered the same way.
std::string web_how() {
  const char* set = std::getenv(web_backend().key_env());
  if (set && *set) return std::string("✓ connected with $") + web_backend().key_env();
  return saved_key(web_backend().key_env()).empty() ? "works without a key, up to a limit" : "✓ connected with a saved key";
}

void connect_web(Dialog& dialog, Term& term) {
  const WebBackend& web = web_backend();
  if (const char* set = std::getenv(web.key_env()); set && *set) {
    term.out(std::string(web.label()) + " uses $" + web.key_env() + "\n");
    return;
  }
  ask_key(dialog, term, web.label(), web.key_env(), [&](const std::string& key, std::string& error) {
    const ToolResult r = web.search(json::Value(json::Object{{"query", "Exa API documentation"}, {"num_results", 1}}), key, g_cancel);
    if (!r.is_error) return true;
    error = r.text.substr(0, r.text.find('\n'));
    return false;
  });
}

void disconnect_web(Term& term) {
  const WebBackend& web = web_backend();
  if (saved_key(web.key_env()).empty()) return term.styled(ansi::yellow, std::string(web.label()) + " has no saved key\n");
  std::string why;
  if (save_key(web.key_env(), "", why)) term.out(std::string("forgot the key for ") + web.label() + "\n");
  else term.styled(ansi::red, visible(why) + "\n");
}

}  // namespace

std::string connect_provider(Dialog& dialog, Term& term, const Config& cfg, const std::string& id) {
  std::string selected = id;
  if (id == web_backend().id()) {
    connect_web(dialog, term);
    return "";
  }
  for (;;) {
    const Provider* p = find_provider(selected);
    if (id.empty()) {
      Choices choices{"Connect a provider"};
      choices.subtitle = "Connect as many as you like: /model lists the models of all of them.";
      choices.search = true;
      for (const Provider& q : providers()) {
        if (q.id == "opencode-go") continue;  // it shares opencode's key
        if (p == &q) choices.selected = choices.items.size();
        choices.items.push_back({q.label, how(q), q.id});
      }
      choices.items.push_back({web_backend().label(), web_how(), web_backend().id()});
      const std::optional<std::string> picked = dialog.pick(std::move(choices));
      if (!picked) return "";
      selected = *picked;
      if (selected == web_backend().id()) {
        connect_web(dialog, term);
        continue;
      }
      p = find_provider(selected);
    }
    if (!p) {
      term.styled(ansi::yellow, "unknown provider " + visible(id) + "\n");
      return "";
    }
    const Connection now = connection(*p);
    if (now == Connection::NotNeeded || (now == Connection::Environment && !id.empty())) return p->id;
    if (now != Connection::None) {
      Choices choices{p->label};
      choices.subtitle = how(*p);
      choices.items.push_back({"Choose one of its models", "", "use"});
      if (now == Connection::SavedKey) choices.items.push_back({"Replace the key", "", "again"});
      if (now == Connection::Browser) choices.items.push_back({"Sign in again", "such as to another account", "again"});
      if (now != Connection::Environment) choices.items.push_back({"Disconnect", "", "forget"});
      const std::optional<std::string> what = dialog.pick(std::move(choices));
      if (what && *what == "use") return p->id;
      if (what && *what == "forget") forget(*p, term);
      if (!what || *what == "forget") {
        if (!id.empty()) return "";
        continue;
      }
    }
    if (p->id == "chatgpt" ? sign_in(dialog, term) : ask_key(dialog, term, p->label, p->key_env, [&](const std::string& key, std::string& error) {
          return check_key(*p, key, cfg, error);
        })) return p->id;
    if (!id.empty()) return "";
  }
}

std::string disconnect_provider(Dialog& dialog, Term& term, const std::string& id) {
  auto saved = [](const Provider& p) {
    const Connection c = connection(p);
    return c == Connection::Browser || c == Connection::SavedKey;
  };
  if (id == web_backend().id()) {
    disconnect_web(term);
    return "";
  }
  const Provider* p = find_provider(id);
  if (id.empty()) {
    Choices choices{"Disconnect a provider"};
    for (const Provider& q : providers())
      if (q.id != "opencode-go" && saved(q)) choices.items.push_back({q.label, how(q), q.id});
    if (!saved_key(web_backend().key_env()).empty())
      choices.items.push_back({web_backend().label(), web_how(), web_backend().id()});
    if (choices.items.empty()) {
      term.out("nothing to disconnect: pikachu has no saved sign-ins or keys\n");
      return "";
    }
    const std::optional<std::string> picked = dialog.pick(std::move(choices));
    if (!picked) return "";
    if (*picked == web_backend().id()) {
      disconnect_web(term);
      return "";
    }
    p = find_provider(*picked);
  }
  if (!p || !saved(*p)) {
    term.styled(ansi::yellow, (p ? p->label + " has no saved sign-in or key" : "unknown provider " + visible(id)) + "\n");
    return "";
  }
  return forget(*p, term) ? p->id : "";
}

}  // namespace ax
