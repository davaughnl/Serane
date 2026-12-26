// Code mode: lets a command that serane runs call MCP tools, so that a script can combine calls and
// filter large results before the model sees them.
//
// `serane mcp call`, in the command, asks the serane that started it to make the call, so approvals and
// everything else work as for the model's own calls. Each command gets a socket of its own, in a folder
// only the user can use, and a random key. Both stop working when serane stops waiting for the command.
#pragma once

#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "json.hpp"
#include "rpc.hpp"

namespace ax {

// $SERANE_CALLS if there couldn't be a server.
constexpr const char* kNoCalls = "unavailable";

// How `serane mcp call` exits.
enum CallExit { kCallOk = 0, kCallFailed = 1, kCallUsage = 2, kCallNotRun = 3, kCallUnknown = 4 };

class CallServer {
 public:
  // Gets {"tool", "input", "raw"} and returns {"exit", "out", "err"}.
  using Handler = std::function<json::Value(const json::Value& call)>;

  // Puts the socket in `dir`. `notify` is called on another thread when there is a call to
  // handle. Null if there can't be one.
  static std::unique_ptr<CallServer> start(const std::string& dir, std::function<void()> notify);
  ~CallServer();  // calls that haven't been handled aren't made
  CallServer(const CallServer&) = delete;
  CallServer& operator=(const CallServer&) = delete;

  std::string address() const { return path_ + ":" + key_; }  // for the command, in $SERANE_CALLS
  bool waiting() const;
  // If `cancel` is set by then, the command gets no answer, so that it can't go on before it is stopped.
  void handle_next(const Handler& handler, const std::atomic<bool>* cancel = nullptr);
  bool used() const { return used_; }

 private:
  struct Call {
    int fd;
    json::Value request;
  };
  struct Client {  // still sending its request
    int fd;
    std::string data;
  };
  CallServer() = default;
  bool listen_at(const std::string& path);
  void run();
  void accept_client(std::vector<Client>& clients) const;
  bool receive(Client& client);
  void take_request(const Client& client);  // queues it, or says why not
  bool next_call(Call& call);

  std::string path_, key_;
  std::function<void()> notify_;
  int listen_ = -1;
  int wake_[2] = {-1, -1};
  std::thread thread_;
  mutable std::mutex mu_;
  std::deque<Call> calls_;
  std::vector<int> unanswered_;  // cancelled calls, whose sockets stay open until this goes
  std::atomic<bool> used_{false};
};

// What a script wants from an MCP result: its structured content as JSON, or else its text.
// `left_out` says what else there was.
std::string mcp_data(const json::Value& result, std::string& left_out);

// `serane mcp call <args>`. Returns the exit status.
int run_mcp_call(int argc, char** argv);

}  // namespace ax
