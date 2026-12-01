// Saved conversations for people to read and choose from, and as reference for the model.
#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "session.hpp"
#include "term_ui.hpp"

namespace ax {

// A saved conversation, and the turns wanted from it (0 for all of them, or up to the last).
struct ChatRef {
  std::string id;
  size_t first = 0, last = 0;
};

// Reads "<chat>", "<chat>:3" or "<chat>:2-5". <chat> is an id, or a number from `shown`.
bool parse_chat_ref(const std::string& text, const std::vector<SessionInfo>& shown, ChatRef& out, std::string& error);

// Lists up to `max` of them (0 for all), numbered from 1. `folders` shows which folder each is from.
void print_sessions(Term& term, const std::vector<SessionInfo>& sessions, size_t max, bool folders);

// Shows the turns `ref` asks for, numbered as /fork and parse_chat_ref() expect.
bool print_chat(Term& term, const ChatRef& ref, std::string& error);

// The most that can go with one prompt, in bytes.
constexpr size_t kMaxReference = 60000;       // from each conversation
constexpr size_t kMaxReferences = 120000;     // in all

// A past conversation to give the model as background.
struct Reference {
  std::string label;     // which one, and which turns
  std::string text;      // prompts and replies in full where they fit. Tool calls are only named: their
                         // output can be long, out of date, or written by someone else
  std::string provider;  // who it was with
  std::string left_out;  // turns that didn't fit, such as "2-9" ("" if none)
};
bool make_reference(const ChatRef& ref, Reference& out, std::string& error);

}  // namespace ax
