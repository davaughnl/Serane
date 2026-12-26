// /handoff: carry on the conversation with another provider or model (see handoff.hpp).
#include "repl.hpp"

#include "handoff.hpp"
#include "provider.hpp"

namespace ax {
namespace {

// The first word of `rest`, which is left holding what follows it.
std::string take_word(std::string& rest) {
  constexpr const char* kSpace = " \t\n";
  const size_t end = rest.find_first_of(kSpace);
  std::string word = rest.substr(0, end);
  const size_t next = end == std::string::npos ? end : rest.find_first_not_of(kSpace, end);
  rest.erase(0, next);
  return word;
}

std::string handed_off_note(const Handoff& handoff, const Config& next, bool with_message, const std::string& from) {
  return "Handed off " + std::to_string(handoff.turns) + (handoff.turns == 1 ? " turn" : " turns") + " (about " +
         fmt_tokens(static_cast<int64_t>(handoff.text.size() / 4)) + " tokens), sent to " + next.provider +
         " with your " + (with_message ? "" : "next ") + "message. To go back: /resume " + from + "\n";
}

}  // namespace

bool Repl::handoff_command(const std::string& input) {
  std::string rest = input;
  if (take_word(rest) != "/handoff") return false;
  if (rest.empty()) {
    list_handoffs();
    return true;
  }
  const std::string target = take_word(rest);
  const size_t colon = target.find(':');  // model ids can have more of them
  hand_off(target.substr(0, colon), colon == std::string::npos ? "" : target.substr(colon + 1), rest);
  return true;
}

void Repl::list_handoffs() {
  const std::string& current = agent_->config().provider;
  Choices choices{"Hand off to"};
  choices.subtitle = "Another model takes over with an account of this conversation. For a certain one: /handoff <provider>:<model>.";
  for (const Provider* p : ready_providers())
    if (p->id != current) choices.items.push_back({p->id, p->label, "/handoff " + p->id});
  if (choices.items.empty())
    return term_.out("no other provider is set up; /handoff " + current + ":<model> hands off to another of its models\n");
  if (present_choices) return present_choices(std::move(choices));
  for (const Choice& c : choices.items) term_.out(c.label + "  " + c.detail + "\n");
  term_.out("hand off with /handoff <provider>[:<model>] [message]\n");
}

void Repl::hand_off(const std::string& provider, const std::string& model, const std::string& message) {
  // Nothing happens to the current conversation unless this works.
  HandoffSource source{agent_->session_id()};
  if (source.id.empty()) {
    if (agent_->started()) return warn("this conversation isn't saved, so it can't be handed off");
    source = agent_->handoff();  // handed over, but nothing has been said since
    if (source.id.empty()) return warn("there's nothing to hand off yet");
  }
  Config next;
  Handoff handoff;
  std::string error;
  if (!handoff_config(agent_->config(), provider, model, next, error)) return warn(error);
  const auto window = configured_model_info(next.provider, next.model).context_window;
  if (!make_handoff(source, handoff_room(window), handoff, error)) return warn(error);
  // The link says which turns the new conversation has, since this one can still go on without it.
  if (source.turns == HandoffSource::kAll) handoff.source.turns = handoff.own_turns;

  replace_agent(next, &handoff);
  message_ = message;

  print_start();
  term_.styled(ansi::dim, handed_off_note(handoff, next, !message.empty(), source.id));
  if (!handoff.left_out.empty())
    term_.styled(ansi::yellow, "  turns " + handoff.left_out + " don't fit; repeat anything important from them\n");
}

}  // namespace ax
