// What the model is told about MCP tools. Their definitions aren't in the request's tool list: the
// `mcp` tool finds, describes and calls them, so that list stays small and never changes.
// Servers write the names, descriptions and schemas, so all of it is data.
#pragma once

#include <set>
#include <string>
#include <vector>

#include "mcp.hpp"

namespace ax {

// The full definition of a tool, as one line of JSON.
std::string mcp_definition(const McpTool& tool);

struct McpText {
  std::string text;
  std::set<std::string> defined;  // the tools it has the full definitions of
};

// Every server, with as much about its tools as fits in `budget` bytes: first the names of as
// many as possible, then what they do, then their full definitions. Smaller servers go first.
McpText mcp_catalog(const std::vector<McpServerView>& servers, size_t budget = 8000);

// The tools that best match `query`, with their definitions. With only `server` (its id), a list of its tools.
McpText mcp_search(const std::vector<McpServerView>& servers, const std::string& query, const std::string& server);

// What is clearly wrong with a tool's input: something required is missing, or something isn't allowed. "" if nothing.
std::string mcp_input_problem(const McpTool& tool, const json::Value& input);

}  // namespace ax
