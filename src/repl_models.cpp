// /model, /login and /logout: one list of every connected provider's models, and connecting providers.
#include <algorithm>
#include <optional>

#include "connect.hpp"
#include "defaults.hpp"
#include "handoff.hpp"
#include "provider.hpp"
#include "relay.hpp"
#include "repl.hpp"
#include "util.hpp"

namespace ax {

namespace {
constexpr auto kListFresh = std::chrono::minutes(5);

std::string label_of(const std::string& provider) {
  const Provider* p = find_provider(provider);
  return p ? p->label : provider;
}

// The models of `provider`, or of all if "", with the one in use selected and a last item for more.
Choices model_choices(const ModelList& list, const std::string& provider, const Config& cfg) {
  Choices choices{provider.empty() ? "Select model" : "Select one of " + label_of(provider) + "'s models"};
  choices.search = true;
  for (size_t i = 0; i < list.models.size(); ++i) {
    const ListedModel& m = list.models[i];
    if (!provider.empty() && m.provider != provider) continue;
    // With none in use yet, start on the one the provider's definition names first.
    if (const Provider* p = find_provider(m.provider); cfg.model.empty() && !choices.selected && p && !p->models.empty() &&
                                                       p->models[0].id == m.id)
      choices.selected = choices.items.size();
    if (m.provider == cfg.provider && m.id == cfg.model)
      choices.selected = choices.items.size(), choices.current = static_cast<long>(choices.items.size());
    choices.items.push_back({m.id, label_of(m.provider) + (m.note.empty() ? "" : " · " + m.note), std::to_string(i)});
  }
  choices.items.push_back({provider.empty() ? "+ Connect a provider" : "All providers' models", "", "more", 0, true});
  return choices;
}
}  // namespace

std::string Repl::setup_command() const {
  if (!agent_->config().provider.empty()) return "";
  return ready_providers().empty() ? "/login" : "/model";
}

const ModelList* Repl::models() {
  const auto now = std::chrono::steady_clock::now();
  if (listed_ && now - listed_at_ < kListFresh) return &*listed_;
  std::string names;
  for (const Provider* p : ready_providers()) names += (names.empty() ? "" : ", ") + p->label;
  if (dialog && !names.empty()) dialog->busy("Loading models", names);
  ModelList list = connected_models(agent_->config());
  if (g_cancel.exchange(false)) return nullptr;
  for (const std::string& problem : list.problems) warn("couldn't load the models of " + problem);
  const bool complete = list.problems.empty();
  listed_ = std::move(list);
  listed_at_ = complete ? now : std::chrono::steady_clock::time_point{};  // ask again next time
  return &*listed_;
}

std::string Repl::connect(const std::string& id) {
  if (relayed()) return warn("keys stay on your own computer: connect the provider there, then start serane ssh with -s"), "";
  const std::string provider = connect_provider(*dialog, term_, agent_->config(), id);
  listed_.reset();
  return provider;
}

void Repl::choose_model(std::string provider) {
  while (dialog) {
    const ModelList* list = models();
    if (!list) return;
    Choices choices = model_choices(*list, provider, agent_->config());
    choices.subtitle = agent_->started() ? "A model of another provider carries on from an account of this conversation."
                                         : "For this conversation and new ones.";
    const std::optional<std::string> picked = dialog->pick(std::move(choices));
    if (!picked) return;
    if (*picked != "more") {
      const ListedModel m = list->models[static_cast<size_t>(std::stoul(*picked))];
      return switch_model(m.provider, m.id);
    }
    provider = provider.empty() ? connect("") : "";
  }
}

void Repl::switch_model(const std::string& provider, const std::string& model) {
  if (!use_model(provider, model)) return;
  std::string error;
  if (!save_default(provider, "model", model, error) || !save_default_provider(provider, error))
    warn("could not save default model: " + error);
}

// Puts this session on the model and says so. False if it stayed where it was with another provider.
bool Repl::use_model(const std::string& provider, const std::string& model) {
  if (provider == agent_->config().provider) {
    agent_->config().model = model;
    agent_->save_settings();
    term_.out("model set to " + visible(model) + "\n");
    return true;
  }
  if (agent_->started() || !agent_->handoff().id.empty()) {
    hand_off(provider, model, "");  // says what happened
    return agent_->config().provider == provider;
  }
  Config next;
  std::string error;
  if (!handoff_config(agent_->config(), provider, model, next, error)) {
    warn(error);
    return false;
  }
  replace_agent(next);
  term_.out("model set to " + visible(model) + " (" + label_of(provider) + ")\n");
  return true;
}

void Repl::replace_agent(const Config& next, const Handoff* handoff) {
  const std::string notes = agent_->pending_notes();  // such as what the user has undone since
  const std::vector<Agent::Attachment> attached = agent_->attachments();
  agent_->clear();  // stops its processes and closes its file
  auto next_agent = std::make_unique<Agent>(next, fe_, &mcp_, &g_cancel);
  next_agent->add_usage(*agent_);
  set_agent(std::move(next_agent));
  if (handoff) agent_->take_over(*handoff);
  if (!notes.empty()) agent_->add_note(notes);
  for (const auto& a : attached)
    if (!a.keep) agent_->attach(a.label, a.text);  // not an account that is replaced by this one
}

void Repl::login_command(const std::string& name, const std::string& arg) {
  if (!dialog) {
    warn(name + " needs a terminal. `serane login` signs in to ChatGPT, and other providers take a key such as OPENAI_API_KEY");
  } else if (name == "/logout") {
    const std::string gone = disconnect_provider(*dialog, term_, arg);
    listed_.reset();
    if (!gone.empty() && gone == agent_->config().provider) warn("this conversation was using it: choose another model with /model");
  } else if (const std::string provider = connect(arg); !provider.empty()) {
    choose_model(provider);
  }
}

void Repl::list_models_as_text() {
  const ModelList* list = models();
  if (!list) return;
  if (list->models.empty()) term_.out("no models to list; enter an ID with /model <id>\n");
  const Config& cfg = agent_->config();
  size_t number = 0;
  for (const ListedModel& m : list->models) {
    const std::string note = m.note.empty() ? "" : " · " + visible(m.note);
    const bool current = m.provider == cfg.provider && m.id == cfg.model;
    term_.out(std::to_string(++number) + ". " + visible(m.id) + "  " + m.provider + note + (current ? "  (current)" : "") + "\n");
  }
  term_.out("choose with /model <number, id or provider:id>\n");
}

void Repl::model_by_name(const std::string& arg) {
  if (arg.find_first_of(" \t\r\n") != std::string::npos) return warn("use /model followed by one model ID or a number from the list");
  if (const std::optional<size_t> number = as_number(arg)) {
    if (!listed_ || *number == 0 || *number > listed_->models.size()) return warn("that model number isn't in the last /model list");
    const ListedModel m = listed_->models[*number - 1];
    return switch_model(m.provider, m.id);
  }
  // provider:model, but model IDs can have colons too.
  const size_t colon = arg.find(':');
  const Provider* p = colon == std::string::npos ? nullptr : find_provider(arg.substr(0, colon));
  if (p && colon + 1 < arg.size()) return switch_model(p->id, arg.substr(colon + 1));
  if (agent_->config().provider.empty()) return warn("say which provider too: /model <provider>:<id>");
  switch_model(agent_->config().provider, arg);
}

bool Repl::model_command(const std::string& input) {
  const size_t space = input.find_first_of(" \t\n");
  const std::string name = input.substr(0, space);
  if (name != "/model" && name != "/login" && name != "/logout") return false;
  const std::string arg = trimmed(space == std::string::npos ? "" : input.substr(space));
  if (name != "/model") login_command(name, arg);
  else if (!arg.empty()) model_by_name(arg);
  else if (dialog) choose_model();
  else list_models_as_text();
  return true;
}

}  // namespace ax
