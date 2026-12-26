// Images and videos for read_file: what the model sees when it reads one.
#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "json.hpp"
#include "tools.hpp"

namespace ax {

enum class MediaKind { None, Image, Video };

// What the start of a file and its name say it is.
MediaKind media_kind(std::string_view head, const std::string& path);

// An image's size in pixels, from its header (PNG, JPEG, GIF, WebP). False if the header can't tell.
bool image_size(std::string_view data, int& width, int& height);
std::string base64(std::string_view data);

// read_file on an image or a video. An image comes back scaled down to at most kMaxImageSide pixels on its long
// side; a video as one contact sheet of evenly spaced frames, between input start and end (seconds), or as a
// single frame with frames: 1. Needs ffmpeg for videos, and ffmpeg or sips to shrink a large image.
ToolResult read_media(MediaKind kind, const std::string& full_path, const std::string& shown_path,
                      const json::Value& in, const ToolContext& ctx);

constexpr int kMaxImageSide = 1568;  // detail the models use; more only costs tokens
}  // namespace ax
