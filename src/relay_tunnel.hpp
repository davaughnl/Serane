// Carries the relay's connections over the input and output of an ordinary ssh command. ssh could forward a socket
// itself, but many servers forbid that. On the server, `serane --relay-bridge <socket>` listens where the serane there
// sends its requests; on the user's computer, RelayTunnel runs it through ssh and connects each of them to the relay.
#pragma once

#include <sys/types.h>

#include <string>
#include <thread>
#include <vector>

namespace ax {

// The server's end. Ends when its input does, or when the socket is deleted. Returns the exit status.
int run_relay_bridge(const std::string& socket_path);

class RelayTunnel {
 public:
  RelayTunnel() = default;
  ~RelayTunnel() { stop(); }
  RelayTunnel(const RelayTunnel&) = delete;
  RelayTunnel& operator=(const RelayTunnel&) = delete;

  // argv runs the server's end. Returns once that is listening. Its connections go to the socket at relay_path.
  bool start(const std::vector<std::string>& argv, const std::string& relay_path, std::string& error);
  void stop();

 private:
  pid_t pid_ = -1;
  int in_ = -1, out_ = -1, wake_[2] = {-1, -1};
  std::thread thread_;
};

}  // namespace ax
