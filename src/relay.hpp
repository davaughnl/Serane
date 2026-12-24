// How `serane ssh` keeps API keys off the server. The serane on the server sends its requests, without credentials,
// to a socket that leads to the user's computer (relay_tunnel.hpp). The relay there adds the credentials and passes them on. It
// accepts nothing else: only requests to the chosen provider's model address, its model list, and web search.
#pragma once

#include <atomic>
#include <memory>
#include <string>
#include <string_view>

namespace ax {

struct Config;

// ---- on the server ----

// What stands in for the provider's address there. HttpClient sends requests for it to the socket.
inline constexpr std::string_view kRelayOrigin = "http://serane.relay";
// Which version of this arrangement a serane speaks: `serane --relay-protocol` prints it.
inline constexpr int kRelayProtocol = 1;
// The socket ($SERANE_RELAY), or "" if this isn't the server's side of `serane ssh`.
const std::string& relay_socket();
inline bool relayed() { return !relay_socket().empty(); }
// The only provider there is on the server's side ($SERANE_RELAY_PROVIDER).
std::string relay_provider();

// ---- on the user's computer ----

class Relay {
 public:
  // cfg is set up for the provider. After max_requests, everything is refused, so a server that has been broken into
  // can't use up the user's allowance.
  Relay(const Config& cfg, int max_requests);
  ~Relay();
  Relay(const Relay&) = delete;
  Relay& operator=(const Relay&) = delete;

  // Listens on a Unix socket at `path`, in a folder that only the user can open.
  bool start(const std::string& path, std::string& error);
  void stop();  // cuts off requests that are under way
  int model_requests() const;
  bool reached_limit() const;

 private:
  struct State;
  std::unique_ptr<State> st_;
};

}  // namespace ax
