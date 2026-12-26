#pragma once

#include <string>
#include <string_view>

namespace ax {

// A bounded suggestion for a failed exact edit. Never used to select a replacement.
std::string edit_hint(std::string_view data, std::string_view expected);

}  // namespace ax
