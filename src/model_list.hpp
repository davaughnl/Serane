// The models of every provider that is connected, for choosing one of them.
#pragma once

#include <string>
#include <vector>

namespace ax {

struct Config;

struct ListedModel {
  std::string provider, id;
  std::string note;  // such as that the provider couldn't be asked, or ""
};

struct ModelList {
  std::vector<ListedModel> models;    // by provider: the one in use first, then in the order of providers()
  std::vector<std::string> problems;  // providers that couldn't be asked; their built-in suggestions are listed
};

// Asks them all at once, so one that is slow or down doesn't hold up the others for long. `only`: just this provider.
ModelList connected_models(const Config& base, const std::string& only = "");

}  // namespace ax
