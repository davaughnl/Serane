#pragma once
#include <string>

#include "axtui/node.hpp"
#include "axtui/theme.hpp"

namespace axtui {

// Headings, lists, code blocks, bold and inline code. Text that is still arriving is
// shown as it would look if it ended there.
Node markdown(const std::string& source, const Look& look);

}  // namespace axtui
