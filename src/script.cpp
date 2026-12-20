#include "script.hpp"

#include <algorithm>
#include <chrono>
#include <deque>
#include <thread>

#include <pthread.h>

#ifdef PIKACHU_HAS_QUICKJS
#include "quickjs.h"
#endif

namespace ax {

#ifndef PIKACHU_HAS_QUICKJS

bool script_engine_available() { return false; }

ScriptOutcome run_script(const std::string&, ScriptHost&, const ScriptLimits&) {
  return {"", "This pikachu was built without the exec tool's JavaScript engine (PIKACHU_EXEC=OFF)."};
}

#else

namespace {

using Clock = std::chrono::steady_clock;

struct Timer {
  int id;
  Clock::time_point due;
  JSValue fn;
};

struct PendingCall {
  std::string name;
  json::Value input;
  JSValue resolve;
};

// Everything a running script needs, reachable from QuickJS callbacks.
struct State {
  ScriptHost* host;
  const ScriptLimits* limits;
  std::string out;
  bool out_full = false;
  bool exited = false;      // exit() was called
  std::string abort;        // why the host ended the script
  bool over_time = false;   // JavaScript ran too long
  Clock::time_point started = Clock::now();
  Clock::duration outside{};  // in tools and timer waits, which don't count as JavaScript's time
  std::vector<Timer> timers;
  std::deque<PendingCall> calls;
  int next_timer = 1;
};

State& state(JSContext* ctx) { return *static_cast<State*>(JS_GetContextOpaque(ctx)); }

long ms(Clock::duration d) { return static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(d).count()); }

std::string str(JSContext* ctx, JSValueConst v) {
  size_t len = 0;
  const char* s = JS_ToCStringLen(ctx, &len, v);
  if (!s) {
    JS_FreeValue(ctx, JS_GetException(ctx));
    return "";
  }
  std::string out(s, len);
  JS_FreeCString(ctx, s);
  return out;
}

// A value as text(): strings as they are, anything else as JSON when it can be.
std::string shown(JSContext* ctx, JSValueConst v) {
  if (JS_IsString(v) || JS_IsUndefined(v) || JS_IsFunction(ctx, v)) return str(ctx, v);
  JSValue json = JS_JSONStringify(ctx, v, JS_UNDEFINED, JS_UNDEFINED);
  std::string out = JS_IsString(json) ? str(ctx, json) : str(ctx, v);
  if (JS_IsException(json)) JS_FreeValue(ctx, JS_GetException(ctx));
  JS_FreeValue(ctx, json);
  return out;
}

bool to_json(JSContext* ctx, JSValueConst v, json::Value& out) {
  JSValue j = JS_JSONStringify(ctx, v, JS_UNDEFINED, JS_UNDEFINED);
  bool ok = JS_IsString(j) && json::try_parse(str(ctx, j), out);
  if (JS_IsException(j)) JS_FreeValue(ctx, JS_GetException(ctx));
  JS_FreeValue(ctx, j);
  return ok;
}

JSValue from_json(JSContext* ctx, const json::Value& v) {
  const std::string text = v.dump();
  return JS_ParseJSON(ctx, text.c_str(), text.size(), "<pikachu>");
}

// Throws something try/catch can't stop: for exit() and for ending a script.
JSValue throw_uncatchable(JSContext* ctx, const char* message) {
  JSValue e = JS_NewError(ctx);
  JS_SetPropertyStr(ctx, e, "message", JS_NewString(ctx, message));
  JS_SetUncatchableError(ctx, e);
  return JS_Throw(ctx, e);
}

void append(State& st, const std::string& text) {
  if (st.out_full) return;
  const size_t room = st.limits->output_chars > st.out.size() ? st.limits->output_chars - st.out.size() : 0;
  if (!st.out.empty()) st.out += "\n";
  if (text.size() > room) {
    st.out += text.substr(0, room) + "\n[pikachu] Output stopped here: text() gave more than " +
              std::to_string(st.limits->output_chars) + " characters. Print less, or only what you need.";
    st.out_full = true;
    return;
  }
  st.out += text;
}

JSValue js_text(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  std::string line;
  for (int i = 0; i < argc; ++i) line += (i ? " " : "") + shown(ctx, argv[i]);
  append(state(ctx), line);
  return JS_UNDEFINED;
}

JSValue js_exit(JSContext* ctx, JSValueConst, int, JSValueConst*) {
  state(ctx).exited = true;
  return throw_uncatchable(ctx, "exit()");
}

JSValue js_nothing(JSContext*, JSValueConst, int, JSValueConst*) { return JS_UNDEFINED; }

JSValue js_no_media(JSContext* ctx, JSValueConst, int, JSValueConst*) {
  return JS_ThrowTypeError(ctx, "pikachu's exec can't return images or audio; use read_file to look at an image");
}

JSValue js_store(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  State& st = state(ctx);
  if (argc < 1 || !JS_IsString(argv[0])) return JS_ThrowTypeError(ctx, "store(key, value) needs a string key");
  json::Value v;
  if (argc < 2 || !to_json(ctx, argv[1], v)) return JS_ThrowTypeError(ctx, "store() takes values JSON can hold");
  const std::string key = str(ctx, argv[0]);
  auto& store = *st.host->store;
  auto it = std::find_if(store.begin(), store.end(), [&](const auto& m) { return m.first == key; });
  if (it != store.end()) it->second = std::move(v);
  else store.emplace_back(key, std::move(v));
  return JS_UNDEFINED;
}

JSValue js_load(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  State& st = state(ctx);
  if (argc < 1 || !JS_IsString(argv[0])) return JS_UNDEFINED;
  const std::string key = str(ctx, argv[0]);
  for (const auto& [k, v] : *st.host->store)
    if (k == key) return from_json(ctx, v);
  return JS_UNDEFINED;
}

JSValue js_set_timeout(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  State& st = state(ctx);
  if (argc < 1 || !JS_IsFunction(ctx, argv[0])) return JS_ThrowTypeError(ctx, "setTimeout(callback, delayMs) needs a function");
  double delay = 0;
  if (argc > 1) JS_ToFloat64(ctx, &delay, argv[1]);
  delay = std::clamp(delay, 0.0, 1e9);
  const int id = st.next_timer++;
  st.timers.push_back({id, Clock::now() + std::chrono::milliseconds(static_cast<long>(delay)), JS_DupValue(ctx, argv[0])});
  return JS_NewInt32(ctx, id);
}

JSValue js_clear_timeout(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  State& st = state(ctx);
  int32_t id = 0;
  if (argc < 1 || JS_ToInt32(ctx, &id, argv[0])) return JS_UNDEFINED;
  for (auto it = st.timers.begin(); it != st.timers.end(); ++it)
    if (it->id == id) {
      JS_FreeValue(ctx, it->fn);
      st.timers.erase(it);
      break;
    }
  return JS_UNDEFINED;
}

// Promise.all constructs its promises in the same JS job. Flush at the next
// microtask, or synchronously before a write, an approval or any other barrier.
JSValue drain_calls(JSContext* ctx, int, JSValueConst*) {
  State& st = state(ctx);
  while (!st.calls.empty()) {
    auto read = std::move(st.calls.front());
    st.calls.pop_front();
    const auto start = Clock::now();
    auto result = st.host->call(read.name, read.input, st.abort);
    st.outside += Clock::now() - start;
    if (!st.abort.empty()) {
      JS_FreeValue(ctx, read.resolve);
      return throw_uncatchable(ctx, st.abort.c_str());
    }
    JSValue value = from_json(ctx, result);
    JSValue status = JS_IsException(value) ? JS_EXCEPTION : JS_Call(ctx, read.resolve, JS_UNDEFINED, 1, &value);
    JS_FreeValue(ctx, read.resolve);
    JS_FreeValue(ctx, value);
    if (JS_IsException(status)) return status;
    JS_FreeValue(ctx, status);
  }
  return JS_UNDEFINED;
}

// tools.<name>(input): input is an object, or a string for the tool's main parameter.
JSValue js_tool(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv, int, JSValueConst* data) {
  State& st = state(ctx);
  const std::string name = str(ctx, data[0]);
  const std::string primary = str(ctx, data[1]);
  json::Value input = json::Value(json::Object{});
  if (argc > 0 && JS_IsString(argv[0])) {
    if (primary.empty()) return JS_ThrowTypeError(ctx, "tools.%s takes an object", name.c_str());
    input = json::Value(json::Object{{primary, str(ctx, argv[0])}});
  } else if (argc > 0 && !JS_IsUndefined(argv[0]) && (!to_json(ctx, argv[0], input) || !input.is_object())) {
    return JS_ThrowTypeError(ctx, "tools.%s takes an object%s", name.c_str(),
                             primary.empty() ? "" : (" or a string (its " + primary + ")").c_str());
  }
  JSValue resolve[2];
  JSValue promise = JS_NewPromiseCapability(ctx, resolve);
  if (JS_IsException(promise)) return promise;
  JS_FreeValue(ctx, resolve[1]);
  const bool queued = st.host->queue_read && st.host->queue_read(name, input, st.calls.size());
  if (queued && st.calls.empty() && JS_EnqueueJob(ctx, drain_calls, 0, nullptr) < 0) {
    JS_FreeValue(ctx, resolve[0]);
    JS_FreeValue(ctx, promise);
    return JS_EXCEPTION;
  }
  st.calls.push_back({name, std::move(input), resolve[0]});
  if (!queued && JS_IsException(drain_calls(ctx, 0, nullptr))) {
    JS_FreeValue(ctx, promise);
    return JS_EXCEPTION;
  }
  return promise;
}

int interrupt(JSContext*, void* opaque) {
  State& st = *static_cast<State*>(opaque);
  if (st.exited || !st.abort.empty()) return 1;
  if (st.host->cancelled && st.host->cancelled()) {
    st.abort = "The user interrupted the script.";
    return 1;
  }
  if (ms(Clock::now() - st.started - st.outside) > st.limits->cpu_ms) {
    st.over_time = true;
    return 1;
  }
  return 0;
}

void set_function(JSContext* ctx, JSValueConst obj, const char* name, JSCFunction* fn, int length) {
  JS_SetPropertyStr(ctx, obj, name, JS_NewCFunction(ctx, fn, name, length));
}

void install(JSContext* ctx, ScriptHost& host) {
  JSValue global = JS_GetGlobalObject(ctx);
  set_function(ctx, global, "text", js_text, 1);
  set_function(ctx, global, "notify", js_text, 1);
  set_function(ctx, global, "exit", js_exit, 0);
  set_function(ctx, global, "store", js_store, 2);
  set_function(ctx, global, "load", js_load, 1);
  set_function(ctx, global, "setTimeout", js_set_timeout, 2);
  set_function(ctx, global, "clearTimeout", js_clear_timeout, 1);
  set_function(ctx, global, "yield_control", js_nothing, 0);
  for (const char* media : {"image", "audio", "generatedImage"}) set_function(ctx, global, media, js_no_media, 1);
  JSValue console = JS_NewObject(ctx);
  for (const char* level : {"log", "info", "warn", "error", "debug"}) set_function(ctx, console, level, js_text, 1);
  JS_SetPropertyStr(ctx, global, "console", console);

  JSValue tools = JS_NewObject(ctx);
  json::Array listed;
  auto add = [&](const std::string& as, const ScriptTool& t) {
    JSValue data[2] = {JS_NewString(ctx, t.name.c_str()), JS_NewString(ctx, t.primary.c_str())};
    JS_SetPropertyStr(ctx, tools, as.c_str(), JS_NewCFunctionData(ctx, js_tool, 1, 0, 2, data));
    JS_FreeValue(ctx, data[0]);
    JS_FreeValue(ctx, data[1]);
  };
  for (const ScriptTool& t : host.tools) {
    add(t.name, t);
    listed.push_back(json::Value(json::Object{{"name", t.name}, {"description", t.description}}));
  }
  for (const auto& [alias, target] : host.aliases)
    for (const ScriptTool& t : host.tools)
      if (t.name == target) add(alias, t);
  JS_SetPropertyStr(ctx, global, "tools", tools);
  JS_SetPropertyStr(ctx, global, "ALL_TOOLS", from_json(ctx, json::Value(std::move(listed))));
  JS_FreeValue(ctx, global);
}

std::string describe_error(JSContext* ctx, JSValueConst e) {
  std::string text = str(ctx, e);
  if (JS_IsError(e)) {
    JSValue stack = JS_GetPropertyStr(ctx, e, "stack");
    if (JS_IsString(stack)) {
      std::string s = str(ctx, stack);
      while (!s.empty() && s.back() == '\n') s.pop_back();
      if (!s.empty()) text += "\n" + s;
    }
    JS_FreeValue(ctx, stack);
  }
  return text;
}

// Runs whatever promise jobs are queued. Returns false if one threw.
bool run_jobs(JSRuntime* rt, std::string& error) {
  for (;;) {
    JSContext* job_ctx = nullptr;
    const int r = JS_ExecutePendingJob(rt, &job_ctx);
    if (r == 0) return true;
    if (r < 0) {
      JSValue e = JS_GetException(job_ctx);
      error = describe_error(job_ctx, e);
      JS_FreeValue(job_ctx, e);
      return false;
    }
  }
}

}  // namespace

bool script_engine_available() { return true; }

static ScriptOutcome run_in_engine(const std::string& code, ScriptHost& host, const ScriptLimits& limits) {
  State st{&host, &limits};
  JSRuntime* rt = JS_NewRuntime();
  JS_SetMemoryLimit(rt, limits.memory_bytes);
  JS_SetMaxStackSize(rt, 256 * 1024);  // the agent may run on a thread with a small stack
  JS_SetInterruptHandler(rt, interrupt, &st);
  JSContext* ctx = JS_NewContext(rt);
  JS_SetContextOpaque(ctx, &st);
  install(ctx, host);

  std::string error;
  Clock::duration waited{};
  JSValue done = JS_Eval(ctx, code.c_str(), code.size(), "exec.js", JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_ASYNC);
  if (JS_IsException(done)) {
    JSValue e = JS_GetException(ctx);
    error = describe_error(ctx, e);
    JS_FreeValue(ctx, e);
  } else {
    for (;;) {
      if (!run_jobs(rt, error)) break;
      const JSPromiseStateEnum s = JS_PromiseState(ctx, done);
      if (s == JS_PROMISE_REJECTED) {
        JSValue e = JS_PromiseResult(ctx, done);
        error = describe_error(ctx, e);
        JS_FreeValue(ctx, e);
      }
      if (s != JS_PROMISE_PENDING || st.exited || !st.abort.empty() || st.over_time) break;
      if (st.timers.empty()) {
        error = "The script is waiting for a promise that nothing will settle.";
        break;
      }
      // The next timer, waiting in steps so an interruption is noticed.
      auto next = std::min_element(st.timers.begin(), st.timers.end(), [](const Timer& a, const Timer& b) { return a.due < b.due; });
      const auto wait_start = Clock::now();
      while (Clock::now() < next->due && ms(waited + (Clock::now() - wait_start)) < limits.wait_ms &&
             !(host.cancelled && host.cancelled()))
        std::this_thread::sleep_for(std::min<Clock::duration>(std::chrono::milliseconds(50), next->due - Clock::now()));
      waited += Clock::now() - wait_start;
      st.outside += Clock::now() - wait_start;
      if (host.cancelled && host.cancelled()) {
        st.abort = "The user interrupted the script.";
        break;
      }
      if (ms(waited) >= limits.wait_ms) {
        error = "The script waited on timers for more than " + std::to_string(limits.wait_ms / 1000) + " seconds.";
        break;
      }
      JSValue fn = next->fn;
      st.timers.erase(next);
      JSValue r = JS_Call(ctx, fn, JS_UNDEFINED, 0, nullptr);
      JS_FreeValue(ctx, fn);
      if (JS_IsException(r)) {
        JSValue e = JS_GetException(ctx);
        if (!st.exited && st.abort.empty() && !st.over_time) error = describe_error(ctx, e);
        JS_FreeValue(ctx, e);
        if (!error.empty() || st.exited || !st.abort.empty() || st.over_time) break;
      }
      JS_FreeValue(ctx, r);
    }
  }
  JS_FreeValue(ctx, done);
  for (auto& read : st.calls) JS_FreeValue(ctx, read.resolve);
  for (Timer& t : st.timers) JS_FreeValue(ctx, t.fn);
  st.timers.clear();
  JS_FreeContext(ctx);
  JS_FreeRuntime(rt);

  ScriptOutcome out{std::move(st.out), ""};
  if (st.exited) return out;
  if (!st.abort.empty()) out.error = st.abort;
  else if (st.over_time) out.error = "The script's JavaScript ran for more than " + std::to_string(limits.cpu_ms / 1000) +
                                     " seconds (time in tools doesn't count). Is there an endless loop?";
  else out.error = std::move(error);
  return out;
}

// On a thread of its own with a large stack: the caller's thread may have a small one, and the tools a script
// calls run on this thread too, below the engine's frames.
ScriptOutcome run_script(const std::string& code, ScriptHost& host, const ScriptLimits& limits) {
  struct Job {
    const std::string& code;
    ScriptHost& host;
    const ScriptLimits& limits;
    ScriptOutcome out;
  } job{code, host, limits, {}};
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, 16u << 20);
  pthread_t thread;
  auto body = [](void* p) -> void* {
    auto* j = static_cast<Job*>(p);
    j->out = run_in_engine(j->code, j->host, j->limits);
    return nullptr;
  };
  const int failed = pthread_create(&thread, &attr, body, &job);
  pthread_attr_destroy(&attr);
  if (failed) return run_in_engine(code, host, limits);
  pthread_join(thread, nullptr);
  return job.out;
}

#endif

}  // namespace ax
