#pragma once
#include "tools.hpp"

namespace ax {
ToolResult search_workspace(const json::Value& input, const ToolContext& ctx);
// Outline returns a preview. A symbol selection sets offset and limit for a normal, ledger-tracked read.
ToolResult select_symbol(const json::Value& input, std::string_view data, long& offset, long& limit);
}
