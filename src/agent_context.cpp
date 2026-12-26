// Keeping the conversation within the context window: compaction and folding old results.
#include <algorithm>
#include <cstdlib>

#include "agent.hpp"
#include "agent_internal.hpp"
#include "fold.hpp"
#include "image_context.hpp"
#include "tags.hpp"
#include "term_ui.hpp"

namespace ax {

using json::Array;
using json::Object;
using json::Value;

namespace {

constexpr int64_t kCompactRetryStep = 50000;  // how much more to wait for after it fails

// A rough token count, on the high side for text. Images cost a few thousand tokens whatever their size in bytes.
int64_t estimate_tokens(const Value& v) {
  if (v.is_string()) return static_cast<int64_t>(v.as_str().size() / 3) + 1;
  if (v.is_object() && v["type"].as_str() == "image") return 5000;
  int64_t n = 0;
  for (const Value& x : v.items()) n += estimate_tokens(x);
  for (const auto& [k, x] : v.members()) n += estimate_tokens(x);
  return n;
}

// The summary that replaces what it covers, exactly as the model returned it.
Value summary_message(const StreamAccumulator& acc) {
  return Value(Object{{"role", "assistant"}, {"content", Value(Array(acc.blocks.begin(), acc.blocks.end()))}});
}

// Splits a tool result into its own text and the instructions that came with it. serane's notes are dropped:
// they are stale by now, but instructions must stay whole. `tags` are the openings and closings of the two.
void split_result(const std::string& text, const std::string& note_open, const std::string& note_close,
                  const std::string& ins_open, const std::string& ins_close, std::string& body, std::string& instructions) {
  for (size_t pos = 0; pos < text.size();) {
    const size_t note = text.find(note_open, pos), ins = text.find(ins_open, pos);
    const size_t at = std::min(note, ins);
    body.append(text, pos, at == std::string::npos ? std::string::npos : at - pos);
    if (at == std::string::npos) break;
    const std::string& close = at == note ? note_close : ins_close;
    size_t end = text.find(close, at);
    end = end == std::string::npos ? text.size() : end + close.size();
    if (at == ins) instructions += "\n" + text.substr(at, end - at);
    pos = end;
  }
}

// What a tool result says, if it is all text.
bool result_text(const Value& content, std::string& text) {
  if (content.is_string()) {
    text = content.as_str();
    return true;
  }
  for (const Value& c : content.items()) {
    if (c["type"].as_str() != "text") return false;
    text += (text.empty() ? "" : "\n") + c["text"].as_str();
  }
  return content.size() > 0;
}

}  // namespace

bool Agent::compact() {
  if (messages_.empty()) return true;
  cancel_->store(false);
  StreamAccumulator acc{StreamCallbacks{}};
  Rejected rejected;
  if (!request(acc, messages_.size(), true, rejected)) {
    if (rejected.problem.empty()) return false;
    if (rejected.too_long && compact_earlier()) return true;  // all of it doesn't fit, but the earlier part did
    if (cancel_->load() || !send(acc, true, rejected)) return false;
  }
  if (!summarized(acc)) return false;
  // The summary replaces everything it covered and goes first, exactly as returned.
  context_tokens_ = 0;
  change(0, messages_.size(), {summary_message(acc)});
  forget_context();
  compact_at_ = compact_threshold();
  return true;
}

void Agent::learn_window(const std::string& error) {
  const int64_t limit = stated_context_limit(error);
  if (limit <= 0 || limit == window_) return;
  window_ = limit;
  // So the conversation is compacted before it gets that long again, instead of after a refused request.
  compact_at_ = std::min(compact_at_, compact_threshold());
}

int64_t Agent::compact_threshold() const {
  return cfg_.compact_at.threshold(window_);
}

void Agent::compact_if_needed() {
  if (!cfg_.auto_compact || context_tokens_ < compact_threshold() / 3) return;  // a short history isn't what is taking up the room
  int64_t tokens = context_tokens_;
  ImageContext context(messages_, messages_.size());
  for (size_t i = unaccepted(); i < messages_.size(); ++i) tokens += estimate_tokens(context[i]);
  if (tokens >= compact_at_ && !compact_earlier()) compact_at_ = tokens + kCompactRetryStep;
}

void Agent::fold_old_results() {
  // The most recent results are what the model is working with; short ones save too little.
  constexpr size_t kKeepRecent = 4;
  constexpr size_t kMinBytes = 1000;
  if (!cfg_.fold_results || messages_.empty()) return;
  stop_warming();  // it may have kept the cache alive until now

  std::map<std::string, const Value*> calls;  // tool_use id -> the call
  for (const Value& m : messages_)
    if (m["role"].as_str() == "assistant")
      for (const Value& b : m["content"].items())
        if (b["type"].as_str() == "tool_use") calls[b["id"].as_str()] = &b;
  std::vector<std::pair<size_t, size_t>> results;  // message, block
  for (size_t i = 0; i < messages_.size(); ++i)
    if (messages_[i]["role"].as_str() == "user")
      for (size_t j = 0; j < messages_[i]["content"].size(); ++j)
        if (messages_[i]["content"].at(j)["type"].as_str() == "tool_result") results.emplace_back(i, j);
  if (results.size() <= kKeepRecent) return;
  auto open_tag = [this](const char* tag) { return std::string("<") + tag + " " + code_ + ">"; };
  auto close_tag = [this](const char* tag) { return std::string("</") + tag + " " + code_ + ">"; };
  const std::string note_open = open_tag(kNoteTag), note_close = close_tag(kNoteTag);
  const std::string ins_open = open_tag(kInstructionsTag), ins_close = close_tag(kInstructionsTag);
  const std::string repeat_note = note_open + "\n[serane] Not shown again: ";
  // A "Not shown again" note points back at an earlier read_file result, which must then stay.
  size_t last_repeat = 0;  // message index + 1
  for (const auto& [i, j] : results)
    if (messages_[i]["content"].at(j)["content"].as_str().rfind(repeat_note, 0) == 0) last_repeat = i + 1;
  results.resize(results.size() - kKeepRecent);

  struct Fold {
    size_t msg, block;
    std::string body, folded, read_path;  // read_path: a read_file's, to read again
    bool whole = false;                    // the result is all instructions or notes: leave it
  };
  std::vector<Fold> folds;
  FoldCosts costs;
  size_t first = messages_.size();
  for (const auto& [i, j] : results) {
    const Value& block = messages_[i]["content"].at(j);
    if (block["tool_use_id"].as_str().empty()) continue;
    std::string text;
    // Images and such stay as they are.
    if (!result_text(block["content"], text) || text.size() < kMinBytes || text.starts_with(kFoldedMark)) continue;
    ++costs.candidates;

    std::string body, instructions;
    split_result(text, note_open, note_close, ins_open, ins_close, body, instructions);
    Fold f{i, j, body, "", ""};
    const auto it = calls.find(block["tool_use_id"].as_str());
    const std::string name = it == calls.end() ? "" : (*it->second)["name"].as_str();
    if (name == "read_file") {
      if (i < last_repeat) continue;
      f.read_path = tool_path(ToolContext{cfg_.cwd, nullptr}, name, (*it->second)["input"]);
      f.folded = std::string(kFoldedMark) + " to save tokens: what read_file showed here is left out. Read the " +
                 "file again if you need it.]";
      if (f.folded.size() * 2 > text.size()) continue;
    } else {
      // The real path is longer than this, by about as much as it doesn't matter.
      f.folded = fold_text(body, std::string(kFoldedMark) + " to save tokens. All of it: {path}]");
      if (f.folded.empty()) continue;
    }
    f.folded += instructions;
    costs.savings += estimate_tokens(Value(text)) - estimate_tokens(Value(f.folded));
    first = std::min(first, i);
    folds.push_back(std::move(f));
  }
  if (folds.empty()) return;

  const CacheInfo& cache = info_.cache;
  const std::string kept = retention();
  int ttl = kept == "long" ? cache.long_ttl : cache.short_ttl;
  if (ttl <= 0) ttl = 300;
  if (const char* t = std::getenv("SERANE_TEST_CACHE_TTL"); t && cfg_.base_url.rfind("http://127.0.0.1:", 0) == 0) ttl = std::atoi(t);
  costs.read = cache.read;
  costs.write = kept == "long" ? cache.long_write : cache.write;
  costs.cache_cold = kept == "none" || cache_base_ == 0 || std::chrono::steady_clock::now() - cache_time_ >= std::chrono::seconds(ttl);
  for (size_t k = first; k < messages_.size(); ++k) costs.suffix += estimate_tokens(messages_[k]);
  costs.suffix -= costs.savings;
  costs.requests = requests_;
  costs.since_last = requests_ - fold_requests_;
  if (!fold_pays(costs)) return;

  std::map<size_t, Value> changed;  // message index -> its new version
  for (Fold& f : folds) {
    if (!f.read_path.empty()) {
      feedback_.forget_content(f.read_path);
    } else {
      const std::string path = processes_.keep(f.body, false);
      const size_t at = f.folded.find("{path}]");
      f.folded.replace(at, 7, path.empty() ? "gone; run it again if you need it]" : path + "]");
    }
    const auto it = changed.try_emplace(f.msg, messages_[f.msg]).first;
    Value& block = it->second.find("content")->items_mut()[f.block];
    block.set("content", f.folded);
  }
  for (auto& [i, message] : changed) change(i, 1, {std::move(message)});
  context_tokens_ = std::max<int64_t>(0, context_tokens_ - costs.savings);
  fold_requests_ = requests_;
  feedback_pending_ = true;
  fe_->notice(Frontend::Level::Info, "folded " + std::to_string(folds.size()) + " older tool result" +
                                         (folds.size() == 1 ? "" : "s") + ", about " + fmt_tokens(costs.savings) +
                                         " fewer tokens in each request" +
                                         (costs.cache_cold ? " (the prompt cache had expired)" : ""));
}

bool Agent::compact_earlier() {
  // Keep the latest reply and everything after it. What comes before it is exactly what an earlier
  // request sent, so it fits, no tool call in it is missing its result, and thinking in the messages
  // that are kept stays valid.
  size_t cut = unaccepted();
  while (cut > 0 && messages_[cut - 1]["role"].as_str() == "assistant") --cut;
  if (cut <= (starts_with_summary() ? 1u : 0u)) return false;

  StreamAccumulator acc{StreamCallbacks{}};
  Rejected rejected;
  if (!request(acc, cut, true, rejected)) {
    if (!rejected.problem.empty()) fe_->notice(Frontend::Level::Warn, "couldn't compact the conversation: " + rejected.problem);
    return false;
  }
  if (!summarized(acc)) return false;
  if (!turn_.summarized) {
    if (cut <= turn_.count) {
      turn_.count = turn_.count - cut + 1;  // the summary and what is left of the earlier turns
      turn_.context_tokens = 0;
      turn_.instructions.reset();
      turn_.known_mcp = {};
    } else {
      turn_.summarized = true;
      turn_.messages.assign(messages_.begin(), messages_.begin() + static_cast<std::ptrdiff_t>(turn_.count));
    }
  }
  context_tokens_ = 0;
  change(0, cut, {summary_message(acc)});
  forget_context();
  compact_at_ = compact_threshold();

  // The last message hasn't been sent yet, so what the summary dropped can still go in it:
  // before a prompt, but after tool results.
  if (unaccepted() < messages_.size()) {
    Value message = messages_.back();
    Array& content = message.find("content")->items_mut();
    const size_t before = content.size();
    // A read that wasn't shown because the lines were earlier in the conversation: they are in the summary now.
    bool renoted = false;
    const std::string mine = std::string("<") + kNoteTag + " " + code_ + ">\n[serane] Not shown again: ";
    for (Value& block : content)
      if (block["type"].as_str() == "tool_result" && block["content"].as_str().rfind(mine, 0) == 0) {
        block.set("content", tagged(kNoteTag, "[serane] Not shown: those lines were in the part of the conversation that "
                                               "was just summarized. Read them again if you need them."));
        renoted = true;
      }
    const bool results = !content.empty() && content[0]["type"].as_str() == "tool_result";
    size_t at = results ? content.size() : 0;
    for (const std::string& text : deliver(Boundary::Compaction))
      content.insert(content.begin() + static_cast<std::ptrdiff_t>(at++), Value(Object{{"type", "text"}, {"text", text}}));
    if (content.size() != before || renoted) change(messages_.size() - 1, 1, {std::move(message)});
  }
  return true;
}

}  // namespace ax
