#pragma once
#include <string>
#include "axtui/canvas.hpp"
namespace axtui {
bool write_png(const Canvas& c, const std::string& path);
}
