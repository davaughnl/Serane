// Paths as they are shown to the user: the home folder written as "~", so a screen or a recording
// doesn't show the account name. Only what is displayed changes; the model and the tools still get
// absolute paths.
#pragma once

#include <string>
#include <string_view>

namespace ax {

// `text` with every occurrence of `home` that is a whole path component written as "~".
// An empty or root `home` changes nothing.
std::string tilde_home(std::string_view text, std::string_view home);
// The same, with $HOME.
std::string tilde_home(std::string_view text);

}  // namespace ax
