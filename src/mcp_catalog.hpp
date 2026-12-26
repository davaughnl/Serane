// The text the model sees about MCP tools. Their definitions stay out of the request's tool list, which is kept
// small and unchanging: the `mcp` tool searches, describes and calls them. Names, descriptions and schemas come
// from the servers, so they are all treated as data.
#pragma once

#include <set>
#include <string>
#include <vector>

#include "mcp.hpp"

namespace ax {

// A tool's whole definition as a single line of JSON.
std::string mcp_definition(const McpTool& tool);

struct McpText {
  std::string text;
  std::set<std::string> defined;  // tools whose full definition is in `text`
};

// All servers, with as much detail as `budget` bytes allow: tool names for as many servers as possible, then
// summaries, then full definitions, smallest servers first.
McpText mcp_catalog(const std::vector<McpServerView>& servers, size_t budget = 8000);

// The tools matching `query` best, with definitions. An empty query with a `server` (its id) lists that server.
McpText mcp_search(const std::vector<McpServerView>& servers, const std::string& query, const std::string& server);

// An obvious fault in a tool's input (a required field missing, or one that isn't allowed), or "".
std::string mcp_input_problem(const McpTool& tool, const json::Value& input);

}  // namespace ax
