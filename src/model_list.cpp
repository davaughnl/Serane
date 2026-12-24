#include "model_list.hpp"

#include <algorithm>
#include <thread>

#include "agent.hpp"
#include "provider.hpp"

namespace ax {

namespace {
constexpr long kListMs = 10000;
}

ModelList connected_models(const Config& base, const std::string& only) {
  std::vector<const Provider*> ready = ready_providers();
  if (!only.empty())
    ready.erase(std::remove_if(ready.begin(), ready.end(), [&](const Provider* p) { return p->id != only; }), ready.end());
  std::stable_partition(ready.begin(), ready.end(), [&](const Provider* p) { return p->id == base.provider; });

  struct Reply {
    std::vector<std::string> ids;
    std::string error;
  };
  std::vector<Reply> replies(ready.size());
  std::vector<std::thread> threads;
  for (size_t i = 0; i < ready.size(); ++i)
    threads.emplace_back([&, i] {
      Config cfg = base;
      Reply& r = replies[i];
      const bool ok = ready[i]->id == base.provider || set_provider(cfg, ready[i]->id, ready[i]->models[0].id, r.error);
      if (ok) list_models(cfg, r.ids, r.error, kListMs);
    });
  for (std::thread& t : threads) t.join();

  ModelList out;
  for (size_t i = 0; i < ready.size(); ++i) {
    const Provider& p = *ready[i];
    for (std::string id : replies[i].ids) {
      std::string note;
      if (const size_t at = id.find("  ("); at != std::string::npos) note = id.substr(at + 2), id.resize(at);
      out.models.push_back({p.id, id, note});
    }
    if (!replies[i].ids.empty()) continue;
    const std::string why = replies[i].error.empty() ? "it listed no models" : replies[i].error;
    out.problems.push_back(p.label + ": " + why);
    for (const ProviderModel& m : p.models) out.models.push_back({p.id, m.id, "suggested; the list couldn't be loaded"});
  }
  return out;
}

}  // namespace ax
