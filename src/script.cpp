#include "script.hpp"

#include <algorithm>
#include <chrono>
#include <deque>
#include <thread>
#include <utility>

#include <pthread.h>

#ifdef SERANE_HAS_QUICKJS
#include "quickjs.h"
#endif

namespace ax {

#ifndef SERANE_HAS_QUICKJS

bool script_engine_available() { return false; }

ScriptOutcome run_script(const std::string&, ScriptHost&, const ScriptLimits&) {
  return {"", "This serane was built without the exec tool's JavaScript engine (SERANE_EXEC=OFF)."};
}

#else

namespace {

using Clock = std::chrono::steady_clock;

constexpr size_t kJsStack = 256 * 1024;  // the agent may run on a thread with a small stack
constexpr size_t kThreadStack = 16u << 20;
constexpr std::chrono::milliseconds kWaitStep{50};  // how soon a wait notices an interruption
constexpr const char* kInterrupted = "The user interrupted the script.";

long ms(Clock::duration d) { return static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(d).count()); }

// ---- values ----

// A reference to a JavaScript value, released when it goes.
class Ref {
 public:
  Ref(JSContext* ctx, JSValue value) : ctx_(ctx), value_(value) {}
  Ref(Ref&& other) noexcept : ctx_(other.ctx_), value_(other.release()) {}
  Ref& operator=(Ref&& other) noexcept {
    std::swap(ctx_, other.ctx_);
    std::swap(value_, other.value_);
    return *this;
  }
  ~Ref() { JS_FreeValue(ctx_, value_); }

  JSValue get() const { return value_; }
  JSValue release() { return std::exchange(value_, JS_UNDEFINED); }
  bool threw() const { return JS_IsException(value_); }

 private:
  JSContext* ctx_;
  JSValue value_;
};

void clear_exception(JSContext* ctx) { JS_FreeValue(ctx, JS_GetException(ctx)); }

std::string str(JSContext* ctx, JSValueConst v) {
  size_t len = 0;
  const char* s = JS_ToCStringLen(ctx, &len, v);
  if (!s) {
    clear_exception(ctx);
    return "";
  }
  std::string out(s, len);
  JS_FreeCString(ctx, s);
  return out;
}

Ref stringify(JSContext* ctx, JSValueConst v) { return Ref(ctx, JS_JSONStringify(ctx, v, JS_UNDEFINED, JS_UNDEFINED)); }

// A value as text(): strings as they are, anything else as JSON when it can be.
std::string shown(JSContext* ctx, JSValueConst v) {
  if (JS_IsString(v) || JS_IsUndefined(v) || JS_IsFunction(ctx, v)) return str(ctx, v);
  const Ref json = stringify(ctx, v);
  std::string out = str(ctx, JS_IsString(json.get()) ? json.get() : v);
  if (json.threw()) clear_exception(ctx);
  return out;
}

bool to_json(JSContext* ctx, JSValueConst v, json::Value& out) {
  const Ref text = stringify(ctx, v);
  const bool ok = JS_IsString(text.get()) && json::try_parse(str(ctx, text.get()), out);
  if (text.threw()) clear_exception(ctx);
  return ok;
}

JSValue from_json(JSContext* ctx, const json::Value& v) {
  const std::string text = v.dump();
  return JS_ParseJSON(ctx, text.c_str(), text.size(), "<serane>");
}

// Throws something try/catch can't stop: for exit() and for ending a script.
JSValue throw_uncatchable(JSContext* ctx, const char* message) {
  JSValue e = JS_NewError(ctx);
  JS_SetPropertyStr(ctx, e, "message", JS_NewString(ctx, message));
  JS_SetUncatchableError(ctx, e);
  return JS_Throw(ctx, e);
}

// Takes ownership of the thrown value.
std::string describe_error(JSContext* ctx, JSValue thrown) {
  const Ref e(ctx, thrown);
  std::string text = str(ctx, e.get());
  if (!JS_IsError(e.get())) return text;
  const Ref stack(ctx, JS_GetPropertyStr(ctx, e.get(), "stack"));
  if (!JS_IsString(stack.get())) return text;
  std::string trace = str(ctx, stack.get());
  trace.erase(trace.find_last_not_of('\n') + 1);  // npos + 1 is 0
  if (!trace.empty()) text += "\n" + trace;
  return text;
}

// ---- one script ----

// What text() has given, up to the limit.
class Output {
 public:
  explicit Output(size_t limit) : limit_(limit) {}

  void add(const std::string& line) {
    if (full_) return;
    const size_t room = limit_ > text_.size() ? limit_ - text_.size() : 0;
    if (!text_.empty()) text_ += "\n";
    full_ = line.size() > room;
    if (!full_) {
      text_ += line;
      return;
    }
    text_ += line.substr(0, room) + "\n[serane] Output stopped here: text() gave more than " + std::to_string(limit_) +
             " characters. Print less, or only what you need.";
  }

  std::string take() { return std::move(text_); }

 private:
  size_t limit_;
  std::string text_;
  bool full_ = false;
};

struct Timer {
  int id;
  Clock::time_point due;
  Ref fn;
};

struct PendingCall {
  std::string name;
  json::Value input;
  Ref resolve;
};

// The runtime and context, which outlive every value made in them.
struct Js {
  JSRuntime* rt = JS_NewRuntime();
  JSContext* ctx = nullptr;

  Js() = default;
  Js(const Js&) = delete;
  Js& operator=(const Js&) = delete;
  ~Js() {
    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);
  }
};

// Everything a running script needs, reachable from QuickJS callbacks.
class Script {
 public:
  Script(ScriptHost& host, const ScriptLimits& limits) : host_(host), limits_(limits), output_(limits.output_chars) {
    JS_SetMemoryLimit(js_.rt, limits.memory_bytes);
    JS_SetMaxStackSize(js_.rt, kJsStack);
    JS_SetInterruptHandler(js_.rt, interrupt, this);
    js_.ctx = JS_NewContext(js_.rt);
    JS_SetContextOpaque(js_.ctx, this);
    install_globals();
    install_tools();
  }

  ScriptOutcome run(const std::string& code) {
    std::string error = evaluate(code);
    ScriptOutcome out{output_.take(), ""};
    if (exited_) return out;
    if (!abort_.empty()) out.error = abort_;
    else if (over_time_)
      out.error = "The script's JavaScript ran for more than " + std::to_string(limits_.cpu_ms / 1000) +
                  " seconds (time in tools doesn't count). Is there an endless loop?";
    else out.error = std::move(error);
    return out;
  }

 private:
  static Script& of(JSContext* ctx) { return *static_cast<Script*>(JS_GetContextOpaque(ctx)); }

  bool ended() const { return exited_ || !abort_.empty() || over_time_; }
  bool cancelled() const { return host_.cancelled && host_.cancelled(); }

  // ---- running it ----

  // Runs the code until it settles, or nothing can move it on. Returns its error, if it threw or got stuck.
  std::string evaluate(const std::string& code) {
    JSContext* ctx = js_.ctx;
    const Ref done(ctx, JS_Eval(ctx, code.c_str(), code.size(), "exec.js", JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_ASYNC));
    if (done.threw()) return describe_error(ctx, JS_GetException(ctx));
    std::string error;
    while (run_jobs(error)) {
      const JSPromiseStateEnum state = JS_PromiseState(ctx, done.get());
      if (state == JS_PROMISE_REJECTED) error = describe_error(ctx, JS_PromiseResult(ctx, done.get()));
      if (state != JS_PROMISE_PENDING || ended()) break;
      if (timers_.empty()) return "The script is waiting for a promise that nothing will settle.";
      if (!fire_next_timer(error)) break;
    }
    return error;
  }

  // Runs whatever promise jobs are queued. Returns false if one threw.
  bool run_jobs(std::string& error) {
    for (;;) {
      JSContext* job_ctx = nullptr;
      const int r = JS_ExecutePendingJob(js_.rt, &job_ctx);
      if (r == 0) return true;
      if (r < 0) {
        error = describe_error(job_ctx, JS_GetException(job_ctx));
        return false;
      }
    }
  }

  // Sleeps until `due`, in steps so an interruption is noticed, or until the script has waited too long.
  void sleep_until(Clock::time_point due) {
    const auto start = Clock::now();
    const auto too_long = [&] { return ms(waited_ + (Clock::now() - start)) >= limits_.wait_ms; };
    while (Clock::now() < due && !too_long() && !cancelled())
      std::this_thread::sleep_for(std::min<Clock::duration>(kWaitStep, due - Clock::now()));
    const auto slept = Clock::now() - start;
    waited_ += slept;
    outside_ += slept;
  }

  // Returns false if the script is over.
  bool fire_next_timer(std::string& error) {
    const auto next = std::min_element(timers_.begin(), timers_.end(),
                                       [](const Timer& a, const Timer& b) { return a.due < b.due; });
    sleep_until(next->due);
    if (cancelled()) {
      abort_ = kInterrupted;
      return false;
    }
    if (ms(waited_) >= limits_.wait_ms) {
      error = "The script waited on timers for more than " + std::to_string(limits_.wait_ms / 1000) + " seconds.";
      return false;
    }
    JSContext* ctx = js_.ctx;
    const Ref fn = std::move(next->fn);
    timers_.erase(next);
    const Ref result(ctx, JS_Call(ctx, fn.get(), JS_UNDEFINED, 0, nullptr));
    if (!result.threw()) return true;
    const JSValue thrown = JS_GetException(ctx);
    if (ended()) {
      JS_FreeValue(ctx, thrown);
      return false;
    }
    error = describe_error(ctx, thrown);
    return error.empty() && !ended();
  }

  static int interrupt(JSContext*, void* opaque) { return static_cast<Script*>(opaque)->should_stop(); }

  bool should_stop() {
    if (exited_ || !abort_.empty()) return true;
    if (cancelled()) {
      abort_ = kInterrupted;
      return true;
    }
    if (ms(Clock::now() - started_ - outside_) <= limits_.cpu_ms) return false;
    over_time_ = true;
    return true;
  }

  // ---- what scripts can call ----

  static JSValue js_text(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    std::string line;
    for (int i = 0; i < argc; ++i) {
      if (i) line += ' ';
      line += shown(ctx, argv[i]);
    }
    of(ctx).output_.add(line);
    return JS_UNDEFINED;
  }

  static JSValue js_exit(JSContext* ctx, JSValueConst, int, JSValueConst*) {
    of(ctx).exited_ = true;
    return throw_uncatchable(ctx, "exit()");
  }

  static JSValue js_nothing(JSContext*, JSValueConst, int, JSValueConst*) { return JS_UNDEFINED; }

  static JSValue js_no_media(JSContext* ctx, JSValueConst, int, JSValueConst*) {
    return JS_ThrowTypeError(ctx, "serane's exec can't return images or audio; use read_file to look at an image");
  }

  auto stored(const std::string& key) {
    return std::find_if(host_.store->begin(), host_.store->end(), [&](const auto& m) { return m.first == key; });
  }

  static JSValue js_store(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    Script& script = of(ctx);
    if (argc < 1 || !JS_IsString(argv[0])) return JS_ThrowTypeError(ctx, "store(key, value) needs a string key");
    json::Value value;
    if (argc < 2 || !to_json(ctx, argv[1], value)) return JS_ThrowTypeError(ctx, "store() takes values JSON can hold");
    const std::string key = str(ctx, argv[0]);
    const auto it = script.stored(key);
    if (it != script.host_.store->end()) it->second = std::move(value);
    else script.host_.store->emplace_back(key, std::move(value));
    return JS_UNDEFINED;
  }

  static JSValue js_load(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    Script& script = of(ctx);
    if (argc < 1 || !JS_IsString(argv[0])) return JS_UNDEFINED;
    const auto it = script.stored(str(ctx, argv[0]));
    return it == script.host_.store->end() ? JS_UNDEFINED : from_json(ctx, it->second);
  }

  static JSValue js_set_timeout(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    Script& script = of(ctx);
    if (argc < 1 || !JS_IsFunction(ctx, argv[0]))
      return JS_ThrowTypeError(ctx, "setTimeout(callback, delayMs) needs a function");
    double delay = 0;
    if (argc > 1) JS_ToFloat64(ctx, &delay, argv[1]);
    const std::chrono::milliseconds wait(static_cast<long>(std::clamp(delay, 0.0, 1e9)));
    const int id = script.next_timer_++;
    script.timers_.push_back({id, Clock::now() + wait, Ref(ctx, JS_DupValue(ctx, argv[0]))});
    return JS_NewInt32(ctx, id);
  }

  static JSValue js_clear_timeout(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto& timers = of(ctx).timers_;
    int32_t id = 0;
    if (argc < 1 || JS_ToInt32(ctx, &id, argv[0])) return JS_UNDEFINED;
    const auto it = std::find_if(timers.begin(), timers.end(), [id](const Timer& t) { return t.id == id; });
    if (it != timers.end()) timers.erase(it);
    return JS_UNDEFINED;
  }

  // Runs the queued calls in order, resolving each one's promise.
  JSValue run_calls() {
    JSContext* ctx = js_.ctx;
    while (!calls_.empty()) {
      const PendingCall pending = std::move(calls_.front());
      calls_.pop_front();
      const auto start = Clock::now();
      const json::Value result = host_.call(pending.name, pending.input, abort_);
      outside_ += Clock::now() - start;
      if (!abort_.empty()) return throw_uncatchable(ctx, abort_.c_str());
      Ref value(ctx, from_json(ctx, result));
      JSValue arg = value.get();
      Ref status(ctx, value.threw() ? JS_EXCEPTION : JS_Call(ctx, pending.resolve.get(), JS_UNDEFINED, 1, &arg));
      if (status.threw()) return status.release();
    }
    return JS_UNDEFINED;
  }

  // Promise.all constructs its promises in the same JS job. Flush at the next
  // microtask, or synchronously before a write, an approval or any other barrier.
  static JSValue drain_calls(JSContext* ctx, int, JSValueConst*) { return of(ctx).run_calls(); }

  // The input of tools.<name>(...): an object, or a string for the tool's main parameter. False after throwing.
  static bool tool_input(JSContext* ctx, int argc, JSValueConst* argv, const std::string& name,
                         const std::string& primary, json::Value& input) {
    input = json::Value(json::Object{});
    if (argc == 0 || JS_IsUndefined(argv[0])) return true;
    if (JS_IsString(argv[0])) {
      if (primary.empty()) {
        JS_ThrowTypeError(ctx, "tools.%s takes an object", name.c_str());
        return false;
      }
      input = json::Value(json::Object{{primary, str(ctx, argv[0])}});
      return true;
    }
    if (to_json(ctx, argv[0], input) && input.is_object()) return true;
    const std::string or_string = primary.empty() ? "" : " or a string (its " + primary + ")";
    JS_ThrowTypeError(ctx, "tools.%s takes an object%s", name.c_str(), or_string.c_str());
    return false;
  }

  static JSValue js_tool(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv, int, JSValueConst* data) {
    const std::string name = str(ctx, data[0]);
    json::Value input;
    if (!tool_input(ctx, argc, argv, name, str(ctx, data[1]), input)) return JS_EXCEPTION;
    return of(ctx).call_tool(name, std::move(input));
  }

  // Queues the call and returns its promise. Unless it can run with the reads around it, it runs now.
  JSValue call_tool(const std::string& name, json::Value input) {
    JSContext* ctx = js_.ctx;
    JSValue resolvers[2];
    Ref promise(ctx, JS_NewPromiseCapability(ctx, resolvers));
    if (promise.threw()) return promise.release();
    Ref resolve(ctx, resolvers[0]);
    JS_FreeValue(ctx, resolvers[1]);
    const bool queued = host_.queue_read && host_.queue_read(name, input, calls_.size());
    if (queued && calls_.empty() && JS_EnqueueJob(ctx, drain_calls, 0, nullptr) < 0) return JS_EXCEPTION;
    calls_.push_back({name, std::move(input), std::move(resolve)});
    if (!queued && JS_IsException(run_calls())) return JS_EXCEPTION;
    return promise.release();
  }

  // ---- setting up ----

  void install_globals() {
    struct Function {
      const char* name;
      JSCFunction* fn;
      int length;
    };
    static constexpr Function kGlobals[] = {
        {"text", js_text, 1},
        {"notify", js_text, 1},
        {"exit", js_exit, 0},
        {"store", js_store, 2},
        {"load", js_load, 1},
        {"setTimeout", js_set_timeout, 2},
        {"clearTimeout", js_clear_timeout, 1},
        {"yield_control", js_nothing, 0},
        {"image", js_no_media, 1},
        {"audio", js_no_media, 1},
        {"generatedImage", js_no_media, 1},
    };
    JSContext* ctx = js_.ctx;
    const Ref global(ctx, JS_GetGlobalObject(ctx));
    const auto define = [ctx](JSValueConst on, const char* name, JSCFunction* fn, int length) {
      JS_SetPropertyStr(ctx, on, name, JS_NewCFunction(ctx, fn, name, length));
    };
    for (const Function& f : kGlobals) define(global.get(), f.name, f.fn, f.length);
    JSValue console = JS_NewObject(ctx);
    for (const char* level : {"log", "info", "warn", "error", "debug"}) define(console, level, js_text, 1);
    JS_SetPropertyStr(ctx, global.get(), "console", console);
  }

  void define_tool(JSValueConst on, const std::string& as, const ScriptTool& tool) {
    JSContext* ctx = js_.ctx;
    const Ref name(ctx, JS_NewString(ctx, tool.name.c_str()));
    const Ref primary(ctx, JS_NewString(ctx, tool.primary.c_str()));
    JSValue data[2] = {name.get(), primary.get()};
    JS_SetPropertyStr(ctx, on, as.c_str(), JS_NewCFunctionData(ctx, js_tool, 1, 0, 2, data));
  }

  // tools.<name> for each tool and alias, and ALL_TOOLS to list them.
  void install_tools() {
    JSContext* ctx = js_.ctx;
    JSValue tools = JS_NewObject(ctx);
    json::Array listed;
    for (const ScriptTool& t : host_.tools) {
      define_tool(tools, t.name, t);
      listed.push_back(json::Value(json::Object{{"name", t.name}, {"description", t.description}}));
    }
    for (const auto& [alias, target] : host_.aliases)
      for (const ScriptTool& t : host_.tools)
        if (t.name == target) define_tool(tools, alias, t);
    const Ref global(ctx, JS_GetGlobalObject(ctx));
    JS_SetPropertyStr(ctx, global.get(), "tools", tools);
    JS_SetPropertyStr(ctx, global.get(), "ALL_TOOLS", from_json(ctx, json::Value(std::move(listed))));
  }

  ScriptHost& host_;
  const ScriptLimits& limits_;
  Js js_;  // before anything holding its values
  Output output_;
  bool exited_ = false;     // exit() was called
  std::string abort_;       // why the host ended the script
  bool over_time_ = false;  // JavaScript ran too long
  const Clock::time_point started_ = Clock::now();
  Clock::duration outside_{};  // in tools and timer waits, which don't count as JavaScript's time
  Clock::duration waited_{};   // on timers
  std::vector<Timer> timers_;
  std::deque<PendingCall> calls_;
  int next_timer_ = 1;
};

// Calls `work` on a new thread with a large stack, or on this one if it can't start.
template <class F>
void on_big_stack(F work) {
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, kThreadStack);
  pthread_t thread;
  const auto body = [](void* f) -> void* {
    (*static_cast<F*>(f))();
    return nullptr;
  };
  const int failed = pthread_create(&thread, &attr, body, &work);
  pthread_attr_destroy(&attr);
  if (failed) work();
  else pthread_join(thread, nullptr);
}

}  // namespace

bool script_engine_available() { return true; }

// On a thread of its own with a large stack: the caller's thread may have a small one, and the tools a script
// calls run on this thread too, below the engine's frames.
ScriptOutcome run_script(const std::string& code, ScriptHost& host, const ScriptLimits& limits) {
  ScriptOutcome out;
  on_big_stack([&] { out = Script(host, limits).run(code); });
  return out;
}

#endif

}  // namespace ax
