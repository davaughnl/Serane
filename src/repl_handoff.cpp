// /handoff: carry on the conversation with another provider or model (see handoff.hpp).
#include "repl.hpp"

#include "handoff.hpp"
#include "provider.hpp"

namespace ax {

bool Repl::handoff_command(const std::string& input) {
  const size_t space = input.find_first_of(" \t\n");
  if (input.substr(0, space) != "/handoff") return false;
  const size_t start = space == std::string::npos ? space : input.find_first_not_of(" \t\n", space);
  if (start == std::string::npos) {
    list_handoffs();
    return true;
  }
  const size_t end = input.find_first_of(" \t\n", start);
  const std::string target = input.substr(start, end == std::string::npos ? end : end - start);
  const size_t message = end == std::string::npos ? end : input.find_first_not_of(" \t\n", end);
  const size_t colon = target.find(':');  // model ids can have more of them
  hand_off(target.substr(0, colon), colon == std::string::npos ? "" : target.substr(colon + 1),
           message == std::string::npos ? "" : input.substr(message));
  return true;
}

void Repl::list_handoffs() {
  const std::string& now = agent_->config().provider;
  Choices choices{"Hand off to"};
  choices.subtitle = "Another model takes over with an account of this conversation. For a certain one: /handoff <provider>:<model>.";
  for (const Provider* p : ready_providers())
    if (p->id != now) choices.items.push_back({p->id, p->label, "/handoff " + p->id});
  if (choices.items.empty()) {
    term_.out("no other provider is set up; /handoff " + now + ":<model> hands off to another of its models\n");
  } else if (present_choices) {
    present_choices(std::move(choices));
  } else {
    for (const Choice& c : choices.items) term_.out(c.label + "  " + c.detail + "\n");
    term_.out("hand off with /handoff <provider>[:<model>] [message]\n");
  }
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
  if (!handoff_config(agent_->config(), provider, model, next, error) ||
      !make_handoff(source, handoff_room(configured_model_info(next.provider, next.model).context_window), handoff, error))
    return warn(error);
  // The link says which turns the new conversation has, since this one can still go on without it.
  if (source.turns == HandoffSource::kAll) handoff.source.turns = handoff.own_turns;

  const Usage used = agent_->totals();
  const std::string notes = agent_->pending_notes();  // such as what the user has undone since
  const std::vector<Agent::Attachment> attached = agent_->attachments();
  agent_->clear();  // stops its processes and closes its file
  agent_ = std::make_unique<Agent>(next, fe_, &mcp_, &g_cancel);
  agent_->add_usage(used);
  agent_->take_over(handoff);
  if (!notes.empty()) agent_->add_note(notes);
  for (const auto& a : attached)
    if (!a.keep) agent_->attach(a.label, a.text);  // not an account that is replaced by this one
  message_ = message;

  print_start();
  term_.styled(ansi::dim, "Handed off " + std::to_string(handoff.turns) + (handoff.turns == 1 ? " turn" : " turns") + " (about " +
                              fmt_tokens(static_cast<int64_t>(handoff.text.size() / 4)) + " tokens), sent to " + next.provider +
                              " with your " + (message.empty() ? "next " : "") + "message. To go back: /resume " + source.id + "\n");
  if (!handoff.left_out.empty())
    term_.styled(ansi::yellow, "  turns " + handoff.left_out + " don't fit; repeat anything important from them\n");
}

}  // namespace ax
