#include "connect.hpp"

#include "agent.hpp"
#include "chatgpt.hpp"
#include "credentials.hpp"
#include "provider.hpp"
#include "term_ui.hpp"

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

bool ask_key(Dialog& dialog, Term& term, const Config& cfg, const Provider& p) {
  std::string problem;
  for (;;) {
    Question q;
    q.title = p.label + " API key";
    q.subtitle = !problem.empty() ? problem : "Kept in ~/.pikachu/keys.json, readable only by you. The model and its commands don't get it.";
    q.placeholder = "paste the key";
    q.secret = true;
    const std::optional<std::string> key = dialog.ask(q);
    if (!key) return false;
    if (key->find_first_of(" \t\r\n") != std::string::npos) {
      problem = "That has spaces in it, so it isn't a key. Try again.";
      continue;
    }
    dialog.busy("Checking the key", p.label);
    std::string error;
    if (!check_key(p, *key, cfg, error)) {
      if (g_cancel.exchange(false)) return false;
      problem = p.label + " didn't accept it (" + error.substr(0, 120) + "). Try again.";
      continue;
    }
    std::string why;
    if (!save_key(p.key_env, *key, why)) {
      term.styled(ansi::red, "couldn't save the key: " + visible(why) + "\n");
      return false;
    }
    term.styled(ansi::green, "connected " + p.label + "\n");
    if (!error.empty()) term.styled(ansi::yellow, "its models couldn't be listed, so the key isn't checked yet: " + visible(error) + "\n");
    return true;
  }
}

}  // namespace

std::string connect_provider(Dialog& dialog, Term& term, const Config& cfg, const std::string& id) {
  std::string selected = id;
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
      const std::optional<std::string> picked = dialog.pick(std::move(choices));
      if (!picked) return "";
      selected = *picked;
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
    if (p->id == "chatgpt" ? sign_in(dialog, term) : ask_key(dialog, term, cfg, *p)) return p->id;
    if (!id.empty()) return "";
  }
}

std::string disconnect_provider(Dialog& dialog, Term& term, const std::string& id) {
  auto saved = [](const Provider& p) {
    const Connection c = connection(p);
    return c == Connection::Browser || c == Connection::SavedKey;
  };
  const Provider* p = find_provider(id);
  if (id.empty()) {
    Choices choices{"Disconnect a provider"};
    for (const Provider& q : providers())
      if (q.id != "opencode-go" && saved(q)) choices.items.push_back({q.label, how(q), q.id});
    if (choices.items.empty()) {
      term.out("nothing to disconnect: pikachu has no saved sign-ins or keys\n");
      return "";
    }
    const std::optional<std::string> picked = dialog.pick(std::move(choices));
    if (!picked) return "";
    p = find_provider(*picked);
  }
  if (!p || !saved(*p)) {
    term.styled(ansi::yellow, (p ? p->label + " has no saved sign-in or key" : "unknown provider " + visible(id)) + "\n");
    return "";
  }
  return forget(*p, term) ? p->id : "";
}

}  // namespace ax
