// Handing a conversation to another provider or model (/handoff). Histories differ between APIs, and the
// reasoning in them can't be read by anyone else, so the new model starts a conversation of its own with a
// bounded account of this one, made from the saved log. No model is asked for a summary: a handoff has to work
// when the old one can't answer, such as at a usage limit.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "session.hpp"

namespace ax {

struct Config;

struct Handoff {
  HandoffSource source;
  std::string title;     // the conversation's, which the new one keeps
  std::string label;     // what is handed over, saved with the prompt it goes with
  std::string text;      // for the model
  size_t own_turns = 0;  // of that conversation
  size_t turns = 0;      // in all, with those of conversations it was itself handed over from
  std::string left_out;  // turns that don't fit, such as "2-9" ("" if none)
};

// The most a handoff can take, in bytes, for a model with this context window in tokens (0 if unknown).
size_t handoff_room(int64_t window);

// Describes the first source.turns turns of a saved conversation, in at most about `room` bytes.
bool make_handoff(const HandoffSource& source, size_t room, Handoff& out, std::string& error);

// The Config for carrying on with `provider` ("" for the one in use) and `model` ("" for the one last chosen
// there, or its default). False if the provider isn't known or isn't signed in.
bool handoff_config(const Config& now, const std::string& provider, const std::string& model, Config& out, std::string& error);

}  // namespace ax
