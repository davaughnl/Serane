// A log for problems with terminals. It's written only if AXTUI_LOG names a file.
#pragma once
#include <string_view>

namespace axtui {

bool logging();
void log(const char* format, ...) __attribute__((format(printf, 1, 2)));
// Escape characters and the like, made readable, and long ones cut short.
void log_bytes(const char* what, std::string_view bytes);

}  // namespace axtui
