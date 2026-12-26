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

// Whether a key is in the environment variable, which wins over a saved one.
bool in_environment(const char* name) {
  const char* value = std::getenv(name);
  return value && *value;
}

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

// Signed in or a key saved here, so there is something to forget.
bool saved_here(const Provider& p) {
  const Connection c = connection(p);
  return c == Connection::Browser || c == Connection::SavedKey;
}

// Web search isn't a model provider, but its key is kept and entered the same way.
std::string web_how() {
  const char* env = web_backend().key_env();
  if (in_environment(env)) return std::string("✓ connected with $") + env;
  return saved_key(env).empty() ? "works without a key, up to a limit" : "✓ connected with a saved key";
}

Choice web_choice() { return {web_backend().label(), web_how(), web_backend().id()}; }

// Every provider with its own key or sign-in: opencode-go shares opencode's.
bool listed(const Provider& p) { return p.id != "opencode-go"; }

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
  const auto open = [&](const std::string& url) {
    term.out("Continue in your browser. If it doesn't open, go to:\n" + url + "\n");
    dialog.busy("Waiting for you to sign in to ChatGPT", "in your browser");
  };
  const bool ok = chatgpt_sign_in(open, done, why);
  if (ok) term.out(done);
  else term.styled(ansi::yellow, (g_cancel.load() ? "sign-in cancelled" : visible(why)) + "\n");
  g_cancel.store(false);
  return ok;
}

// Asks for a key until `accepts` takes one, and saves it. `accepts` may take a key it couldn't check, and
// say why in `error`.
bool ask_key(Dialog& dialog, Term& term, const std::string& label, const std::string& key_env,
             const std::function<bool(const std::string& key, std::string& error)>& accepts) {
  Question question;
  question.title = label + " API key";
  question.subtitle = "Kept in ~/.serane/keys.json, readable only by you. The model and its commands don't get it.";
  question.placeholder = "paste the key";
  question.secret = true;
  for (;;) {
    const std::optional<std::string> key = dialog.ask(question);
    if (!key) return false;
    if (key->find_first_of(" \t\r\n") != std::string::npos) {
      question.subtitle = "That has spaces in it, so it isn't a key. Try again.";
      continue;
    }
    dialog.busy("Checking the key", label);
    std::string error;
    if (!accepts(*key, error)) {
      if (g_cancel.exchange(false)) return false;
      question.subtitle = label + " didn't accept it (" + error.substr(0, 120) + "). Try again.";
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

void connect_web(Dialog& dialog, Term& term) {
  const WebBackend& web = web_backend();
  if (in_environment(web.key_env())) {
    term.out(std::string(web.label()) + " uses $" + web.key_env() + "\n");
    return;
  }
  ask_key(dialog, term, web.label(), web.key_env(), [&](const std::string& key, std::string& error) {
    const json::Value query(json::Object{{"query", "Exa API documentation"}, {"num_results", 1}});
    const ToolResult result = web.search(query, key, g_cancel);
    if (result.is_error) error = result.text.substr(0, result.text.find('\n'));
    return !result.is_error;
  });
}

void disconnect_web(Term& term) {
  const WebBackend& web = web_backend();
  if (saved_key(web.key_env()).empty()) {
    term.styled(ansi::yellow, std::string(web.label()) + " has no saved key\n");
    return;
  }
  std::string why;
  if (save_key(web.key_env(), "", why)) term.out(std::string("forgot the key for ") + web.label() + "\n");
  else term.styled(ansi::red, visible(why) + "\n");
}

// The list of providers, with `current` selected. Returns an id, or nothing if the user went back.
std::optional<std::string> pick_provider(Dialog& dialog, const std::string& current) {
  Choices choices{"Connect a provider"};
  choices.subtitle = "Connect as many as you like: /model lists the models of all of them.";
  choices.search = true;
  for (const Provider& p : providers()) {
    if (!listed(p)) continue;
    if (p.id == current) choices.selected = choices.items.size();
    choices.items.push_back({p.label, how(p), p.id});
  }
  choices.items.push_back(web_choice());
  return dialog.pick(std::move(choices));
}

// What to do with a provider that is connected: "use", "again", "forget", or nothing.
std::optional<std::string> pick_action(Dialog& dialog, const Provider& p, Connection now) {
  Choices choices{p.label};
  choices.subtitle = how(p);
  choices.items.push_back({"Choose one of its models", "", "use"});
  if (now == Connection::SavedKey) choices.items.push_back({"Replace the key", "", "again"});
  if (now == Connection::Browser) choices.items.push_back({"Sign in again", "such as to another account", "again"});
  if (now != Connection::Environment) choices.items.push_back({"Disconnect", "", "forget"});
  return dialog.pick(std::move(choices));
}

}  // namespace

std::string connect_provider(Dialog& dialog, Term& term, const Config& cfg, const std::string& id) {
  if (id == web_backend().id()) {
    connect_web(dialog, term);
    return "";
  }
  // Going back from a provider returns to the list, unless `id` named it.
  std::string selected = id;
  for (;;) {
    if (id.empty()) {
      const std::optional<std::string> picked = pick_provider(dialog, selected);
      if (!picked) return "";
      selected = *picked;
      if (selected == web_backend().id()) {
        connect_web(dialog, term);
        continue;
      }
    }
    const Provider* p = find_provider(selected);
    if (!p) {
      term.styled(ansi::yellow, "unknown provider " + visible(id) + "\n");
      return "";
    }
    const Connection now = connection(*p);
    if (now == Connection::NotNeeded || (now == Connection::Environment && !id.empty())) return p->id;
    if (now != Connection::None) {
      const std::optional<std::string> what = pick_action(dialog, *p, now);
      if (what == "use") return p->id;
      if (what == "forget") forget(*p, term);
      if (!what || what == "forget") {
        if (!id.empty()) return "";
        continue;
      }
    }
    const auto check = [&](const std::string& key, std::string& error) { return check_key(*p, key, cfg, error); };
    if (p->id == "chatgpt" ? sign_in(dialog, term) : ask_key(dialog, term, p->label, p->key_env, check)) return p->id;
    if (!id.empty()) return "";
  }
}

std::string disconnect_provider(Dialog& dialog, Term& term, const std::string& id) {
  std::string selected = id;
  if (id.empty()) {
    Choices choices{"Disconnect a provider"};
    for (const Provider& p : providers())
      if (listed(p) && saved_here(p)) choices.items.push_back({p.label, how(p), p.id});
    if (!saved_key(web_backend().key_env()).empty()) choices.items.push_back(web_choice());
    if (choices.items.empty()) {
      term.out("nothing to disconnect: serane has no saved sign-ins or keys\n");
      return "";
    }
    const std::optional<std::string> picked = dialog.pick(std::move(choices));
    if (!picked) return "";
    selected = *picked;
  }
  if (selected == web_backend().id()) {
    disconnect_web(term);
    return "";
  }
  const Provider* p = find_provider(selected);
  if (!p || !saved_here(*p)) {
    term.styled(ansi::yellow, (p ? p->label + " has no saved sign-in or key" : "unknown provider " + visible(id)) + "\n");
    return "";
  }
  return forget(*p, term) ? p->id : "";
}

}  // namespace ax
