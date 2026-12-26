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

// The openings and closings of serane's notes and of instructions, in this conversation's tool results.
struct Tags {
  std::string note_open, note_close, ins_open, ins_close;
  std::string repeat_note;  // how a "Not shown again" result starts

  explicit Tags(const std::string& code)
      : note_open(std::string("<") + kNoteTag + " " + code + ">"),
        note_close(std::string("</") + kNoteTag + " " + code + ">"),
        ins_open(std::string("<") + kInstructionsTag + " " + code + ">"),
        ins_close(std::string("</") + kInstructionsTag + " " + code + ">"),
        repeat_note(note_open + "\n[serane] Not shown again: ") {}
};

// A tool result's own text, and the instructions that came with it.
struct Parts {
  std::string body, instructions;
};

// serane's notes are dropped: they are stale by now, but instructions must stay whole.
Parts split_result(const std::string& text, const Tags& tags) {
  Parts out;
  size_t pos = 0;
  while (pos < text.size()) {
    const size_t note = text.find(tags.note_open, pos), ins = text.find(tags.ins_open, pos);
    const size_t at = std::min(note, ins);
    if (at == std::string::npos) {
      out.body.append(text, pos);
      break;
    }
    out.body.append(text, pos, at - pos);
    const std::string& close = at == note ? tags.note_close : tags.ins_close;
    const size_t found = text.find(close, at);
    pos = found == std::string::npos ? text.size() : found + close.size();
    if (at == ins) out.instructions += "\n" + text.substr(at, pos - at);
  }
  return out;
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

// Where a tool result is in the history.
struct ResultAt {
  size_t message, block;
};

std::vector<ResultAt> tool_results(const Array& messages) {
  std::vector<ResultAt> out;
  for (size_t i = 0; i < messages.size(); ++i) {
    if (messages[i]["role"].as_str() != "user") continue;
    const Value& content = messages[i]["content"];
    for (size_t j = 0; j < content.size(); ++j)
      if (content.at(j)["type"].as_str() == "tool_result") out.push_back({i, j});
  }
  return out;
}

// tool_use id -> the call
std::map<std::string, const Value*> tool_calls(const Array& messages) {
  std::map<std::string, const Value*> calls;
  for (const Value& m : messages) {
    if (m["role"].as_str() != "assistant") continue;
    for (const Value& b : m["content"].items())
      if (b["type"].as_str() == "tool_use") calls[b["id"].as_str()] = &b;
  }
  return calls;
}

struct Fold {
  ResultAt at;
  std::string body, folded;
  std::string read_path;  // a read_file's, to read again
};

// The results worth folding, and what folding them saves.
struct FoldPlan {
  std::vector<Fold> folds;
  int candidates = 0;
  int64_t savings = 0;
};

FoldPlan plan_folds(const Array& messages, const Tags& tags, const std::string& cwd) {
  // The most recent results are what the model is working with; short ones save too little.
  constexpr size_t kKeepRecent = 4;
  constexpr size_t kMinBytes = 1000;
  FoldPlan plan;
  std::vector<ResultAt> results = tool_results(messages);
  if (results.size() <= kKeepRecent) return plan;
  const auto block_at = [&](const ResultAt& r) -> const Value& { return messages[r.message]["content"].at(r.block); };

  // A "Not shown again" note points back at an earlier read_file result, which must then stay.
  size_t last_repeat = 0;  // message index + 1
  for (const ResultAt& r : results)
    if (block_at(r)["content"].as_str().starts_with(tags.repeat_note)) last_repeat = r.message + 1;
  results.resize(results.size() - kKeepRecent);

  const auto calls = tool_calls(messages);
  for (const ResultAt& r : results) {
    const Value& block = block_at(r);
    const std::string& id = block["tool_use_id"].as_str();
    std::string text;
    // Images and such stay as they are.
    if (id.empty() || !result_text(block["content"], text) || text.size() < kMinBytes || text.starts_with(kFoldedMark))
      continue;
    ++plan.candidates;

    const Parts parts = split_result(text, tags);
    Fold fold{r, parts.body, "", ""};
    const auto call = calls.find(id);
    const std::string name = call == calls.end() ? "" : (*call->second)["name"].as_str();
    if (name == "read_file") {
      if (r.message < last_repeat) continue;
      fold.read_path = tool_path(ToolContext{cwd, nullptr}, name, (*call->second)["input"]);
      fold.folded = std::string(kFoldedMark) + " to save tokens: what read_file showed here is left out. Read the " +
                    "file again if you need it.]";
      if (fold.folded.size() * 2 > text.size()) continue;
    } else {
      // The real path is longer than this, by about as much as it doesn't matter.
      fold.folded = fold_text(parts.body, std::string(kFoldedMark) + " to save tokens. All of it: {path}]");
      if (fold.folded.empty()) continue;
    }
    fold.folded += parts.instructions;
    plan.savings += estimate_tokens(Value(text)) - estimate_tokens(Value(fold.folded));
    plan.folds.push_back(std::move(fold));
  }
  return plan;
}

// How long the provider keeps a cached prompt, in seconds. Tests can shorten it for a server on this machine.
int cache_seconds(const CacheInfo& cache, const std::string& kept, const std::string& base_url) {
  if (const char* t = std::getenv("SERANE_TEST_CACHE_TTL"); t && base_url.starts_with("http://127.0.0.1:"))
    return std::atoi(t);
  const int ttl = kept == "long" ? cache.long_ttl : cache.short_ttl;
  return ttl <= 0 ? 300 : ttl;
}

// "Not shown again" results in `content` whose earlier lines are gone get `instead`. Whether there were any.
bool replace_repeats(Array& content, const std::string& repeat_note, const std::string& instead) {
  bool any = false;
  for (Value& block : content) {
    if (block["type"].as_str() != "tool_result" || !block["content"].as_str().starts_with(repeat_note)) continue;
    block.set("content", instead);
    any = true;
  }
  return any;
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
  if (!cfg_.fold_results || messages_.empty()) return;
  stop_warming();  // it may have kept the cache alive until now

  FoldPlan plan = plan_folds(messages_, Tags(code_), cfg_.cwd);
  if (plan.folds.empty()) return;

  const CacheInfo& cache = info_.cache;
  const std::string kept = retention();
  const auto ttl = std::chrono::seconds(cache_seconds(cache, kept, cfg_.base_url));
  FoldCosts costs;
  costs.candidates = plan.candidates;
  costs.savings = plan.savings;
  costs.read = cache.read;
  costs.write = kept == "long" ? cache.long_write : cache.write;
  costs.cache_cold = kept == "none" || cache_base_ == 0 || std::chrono::steady_clock::now() - cache_time_ >= ttl;
  // Everything from the first folded message on is written to the cache again.
  for (size_t k = plan.folds.front().at.message; k < messages_.size(); ++k) costs.suffix += estimate_tokens(messages_[k]);
  costs.suffix -= costs.savings;
  costs.requests = requests_;
  costs.since_last = requests_ - fold_requests_;
  if (!fold_pays(costs)) return;

  std::map<size_t, Value> changed;  // message index -> its new version
  for (Fold& f : plan.folds) {
    if (!f.read_path.empty()) {
      feedback_.forget_content(f.read_path);
    } else {
      const std::string path = processes_.keep(f.body, false);
      const size_t at = f.folded.find("{path}]");
      f.folded.replace(at, 7, path.empty() ? "gone; run it again if you need it]" : path + "]");
    }
    const auto it = changed.try_emplace(f.at.message, messages_[f.at.message]).first;
    Value& block = it->second.find("content")->items_mut()[f.at.block];
    block.set("content", f.folded);
  }
  for (auto& [i, message] : changed) change(i, 1, {std::move(message)});
  context_tokens_ = std::max<int64_t>(0, context_tokens_ - costs.savings);
  fold_requests_ = requests_;
  feedback_pending_ = true;
  const size_t count = plan.folds.size();
  fe_->notice(Frontend::Level::Info, "folded " + std::to_string(count) + " older tool result" + (count == 1 ? "" : "s") +
                                         ", about " + fmt_tokens(costs.savings) + " fewer tokens in each request" +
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
  shorten_turn_start(cut);
  context_tokens_ = 0;
  change(0, cut, {summary_message(acc)});
  forget_context();
  compact_at_ = compact_threshold();

  if (unaccepted() < messages_.size()) amend_unsent();
  return true;
}

void Agent::shorten_turn_start(size_t cut) {
  if (turn_.summarized) return;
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

// The last message hasn't been sent yet, so what the summary dropped can still go in it:
// before a prompt, but after tool results.
void Agent::amend_unsent() {
  Value message = messages_.back();
  Array& content = message.find("content")->items_mut();
  const size_t before = content.size();
  // A read that wasn't shown because the lines were earlier in the conversation: they are in the summary now.
  const bool renoted = replace_repeats(
      content, Tags(code_).repeat_note,
      tagged(kNoteTag, "[serane] Not shown: those lines were in the part of the conversation that "
                       "was just summarized. Read them again if you need them."));
  const bool results = !content.empty() && content[0]["type"].as_str() == "tool_result";
  size_t at = results ? content.size() : 0;
  for (const std::string& text : deliver(Boundary::Compaction))
    content.insert(content.begin() + static_cast<std::ptrdiff_t>(at++), Value(Object{{"type", "text"}, {"text", text}}));
  if (content.size() != before || renoted) change(messages_.size() - 1, 1, {std::move(message)});
}

}  // namespace ax
