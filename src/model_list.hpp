// The models of all connected providers, to choose one from.
#pragma once

#include <string>
#include <vector>

namespace ax {

struct Config;

struct ListedModel {
  std::string provider, id;
  std::string note;  // e.g. that the provider couldn't be asked, or ""
};

struct ModelList {
  std::vector<ListedModel> models;    // by provider: the one in use first, then in providers() order
  std::vector<std::string> problems;  // providers that couldn't be asked; their built-in suggestions are listed
};

// Asks all providers at once, so a slow one doesn't hold up the rest. `only` limits it to that provider.
ModelList connected_models(const Config& base, const std::string& only = "");

}  // namespace ax
