#include "model_list.hpp"

#include <algorithm>
#include <thread>

#include "agent.hpp"
#include "provider.hpp"

namespace ax {

ModelList connected_models(const Config& base, const std::string& only) {
  constexpr long kTimeoutMs = 10000;
  std::vector<const Provider*> ready = ready_providers();
  if (!only.empty()) std::erase_if(ready, [&](const Provider* p) { return p->id != only; });
  std::stable_partition(ready.begin(), ready.end(), [&](const Provider* p) { return p->id == base.provider; });

  struct Reply {
    std::vector<std::string> ids;
    std::string error;
  };
  std::vector<Reply> replies(ready.size());
  std::vector<std::thread> threads;  // not jthread: Apple's libc++ lacks it
    for (size_t i = 0; i < ready.size(); ++i)
    threads.emplace_back([&, i] {
      Config cfg = base;
      const Provider& p = *ready[i];
      Reply& r = replies[i];
      if (p.id == base.provider || set_provider(cfg, p.id, p.models[0].id, r.error))
        list_models(cfg, r.ids, r.error, kTimeoutMs);
    });
  for (std::thread& t : threads) t.join();

  ModelList out;
  for (size_t i = 0; i < ready.size(); ++i) {
    const Provider& p = *ready[i];
    const Reply& r = replies[i];
    for (std::string id : r.ids) {
      std::string note;  // follows the id after two spaces, in parentheses
      if (const size_t at = id.find("  ("); at != std::string::npos) note = id.substr(at + 2), id.resize(at);
      out.models.push_back({p.id, std::move(id), std::move(note)});
    }
    if (!r.ids.empty()) continue;
    out.problems.push_back(p.label + ": " + (r.error.empty() ? "it listed no models" : r.error));
    for (const ProviderModel& m : p.models) out.models.push_back({p.id, m.id, "suggested; the list couldn't be loaded"});
  }
  return out;
}

}  // namespace ax
