// The tags pikachu wraps its own text in for the model: notes, instruction files and MCP tool listings. Each
// carries the session's random code, so text in files or command output can't pass itself off as one.
#pragma once

namespace ax {

inline constexpr const char* kNoteTag = "pikachu-note";
inline constexpr const char* kInstructionsTag = "pikachu-instructions";
inline constexpr const char* kToolsTag = "pikachu-tools";

}  // namespace ax
