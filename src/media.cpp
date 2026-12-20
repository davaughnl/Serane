#include "media.hpp"

#include "file_io.hpp"
#include "rpc.hpp"
#include "run_process.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <vector>

#include <unistd.h>

namespace ax {
using namespace json;
namespace fs = std::filesystem;

namespace {
constexpr size_t kMaxSendBytes = 3750000;  // raw bytes; 5 MB once in base64, the smallest API limit
constexpr long kStepMs = 30000;            // per ffmpeg or sips run
constexpr int kDefaultFrames = 8, kMaxFrames = 16;

ToolResult fail(std::string text) { return {std::move(text), true}; }

unsigned be16(std::string_view d, size_t at) {
  return (static_cast<unsigned char>(d[at]) << 8) | static_cast<unsigned char>(d[at + 1]);
}
unsigned le16(std::string_view d, size_t at) {
  return static_cast<unsigned char>(d[at]) | (static_cast<unsigned char>(d[at + 1]) << 8);
}
unsigned le24(std::string_view d, size_t at) { return le16(d, at) | (static_cast<unsigned char>(d[at + 2]) << 16); }
unsigned be32(std::string_view d, size_t at) { return (be16(d, at) << 16) | be16(d, at + 2); }

std::string lower_extension(const std::string& path) {
  std::string ext = fs::path(path).extension().string();
  std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return std::tolower(c); });
  return ext;
}

const char* image_mime(std::string_view d) {
  if (d.starts_with("\x89PNG")) return "image/png";
  if (d.starts_with("\xFF\xD8\xFF")) return "image/jpeg";
  if (d.starts_with("GIF8")) return "image/gif";
  if (d.size() >= 12 && d.starts_with("RIFF") && d.substr(8, 4) == "WEBP") return "image/webp";
  return nullptr;
}

// A temporary folder, removed with this.
struct TempDir {
  fs::path path;
  TempDir() {
    std::string pattern = (fs::temp_directory_path() / "pikachu-media-XXXXXX").string();
    if (mkdtemp(pattern.data())) path = pattern;
  }
  ~TempDir() {
    std::error_code ec;
    if (!path.empty()) fs::remove_all(path, ec);
  }
};

struct Tools {
  std::string ffmpeg = which("ffmpeg"), ffprobe = which("ffprobe"), sips = which("sips");
  bool has(const std::string& p) const { return fs::path(p).is_absolute(); }
};

bool run_ok(const std::vector<std::string>& argv, const ToolContext& ctx, std::string* output = nullptr) {
  const ProcResult r = run_process(argv, ctx.cwd, kStepMs, ctx.cancel);
  if (output) *output = r.output;
  return r.spawn_error.empty() && !r.timed_out && !r.interrupted && r.code == 0;
}

std::string seconds(double s) {
  char buf[32];
  std::snprintf(buf, sizeof buf, s < 10 ? "%.2f" : "%.1f", s);
  return buf;
}

std::string pixels(int w, int h) { return std::to_string(w) + "x" + std::to_string(h); }

ToolResult image_result(const std::string& text, const std::string& data, const char* mime) {
  ToolResult res;
  res.text = text;
  res.content = Value(Array{
      Value(Object{{"type", "text"}, {"text", text}}),
      Value(Object{{"type", "image"},
                   {"source", Value(Object{{"type", "base64"}, {"media_type", mime}, {"data", base64(data)}})}})});
  return res;
}

// Scales `in` to fit within side x side pixels, as PNG or JPEG. False if no tool could.
bool shrink(const Tools& tools, const std::string& in, const fs::path& out, int side, bool jpeg, const ToolContext& ctx) {
  const std::string s = std::to_string(side);
  if (tools.has(tools.ffmpeg)) {
    std::vector<std::string> argv{tools.ffmpeg, "-v", "error", "-nostdin", "-i", in, "-frames:v", "1", "-vf",
                                  "scale=w=" + s + ":h=" + s + ":force_original_aspect_ratio=decrease"};
    if (jpeg) argv.insert(argv.end(), {"-q:v", "3"});
    argv.insert(argv.end(), {"-y", out.string()});
    if (run_ok(argv, ctx)) return true;
  }
  if (tools.has(tools.sips))
    return run_ok({tools.sips, "-Z", s, "-s", "format", jpeg ? "jpeg" : "png", in, "--out", out.string()}, ctx);
  return false;
}

ToolResult read_image(const std::string& full, const std::string& shown, const ToolContext& ctx) {
  std::string data, error;
  if (!read_all(full, data, error)) return fail(error);
  const char* mime = image_mime(data);
  if (!mime) return fail("not a PNG, JPEG, GIF or WebP image: " + shown);
  int w = 0, h = 0;
  const bool sized = image_size(data, w, h);
  const std::string size = sized ? pixels(w, h) : "unknown size";
  const bool animated_gif = std::string_view(mime) == "image/gif" && data.find("NETSCAPE2.0") != std::string::npos;
  if (sized && std::max(w, h) <= kMaxImageSide && data.size() <= kMaxSendBytes && !animated_gif)
    return image_result(shown + " (" + size + ")", data, mime);

  const Tools tools;
  TempDir dir;
  if (dir.path.empty()) return fail("couldn't make a temporary folder to scale " + shown);
  // Photos stay JPEG; screenshots and drawings keep PNG's sharp edges unless that is still too big.
  bool jpeg = std::string_view(mime) == "image/jpeg" || std::string_view(mime) == "image/webp";
  for (int attempt = 0; attempt < 2; ++attempt, jpeg = true) {
    const fs::path out = dir.path / (jpeg ? "image.jpg" : "image.png");
    if (!shrink(tools, full, out, kMaxImageSide, jpeg, ctx)) break;
    std::string small;
    if (!read_all(out.string(), small, error)) return fail(error);
    int sw = 0, sh = 0;
    if (small.size() > kMaxSendBytes && !jpeg) continue;
    if (small.size() > kMaxSendBytes) return fail(shown + " is still too large to show after scaling it down");
    image_size(small, sw, sh);
    std::string text = shown + " (" + size + ", shown at " + pixels(sw, sh) + ")";
    if (animated_gif) text += ", first frame of an animated GIF";
    return image_result(text, small, jpeg ? "image/jpeg" : "image/png");
  }
  if (data.size() <= kMaxSendBytes && !(sized && std::max(w, h) > 8000))
    return image_result(shown + " (" + size + ", at full size: install ffmpeg to scale large images)", data, mime);
  return fail(shown + " (" + size + ") is too large to show. Install ffmpeg to scale it down.");
}

struct VideoInfo {
  double duration = 0;
  int width = 0, height = 0;
};

bool probe(const Tools& tools, const std::string& full, const ToolContext& ctx, VideoInfo& info, std::string& error) {
  std::string out;
  if (!run_ok({tools.ffprobe, "-v", "error", "-select_streams", "v:0", "-show_entries",
               "format=duration:stream=width,height,duration", "-of", "json", full}, ctx, &out)) {
    error = "ffprobe couldn't read it as a video";
    return false;
  }
  try {
    const Value v = parse(out);
    const Value& stream = v["streams"].at(0);
    info.width = static_cast<int>(stream["width"].as_num());
    info.height = static_cast<int>(stream["height"].as_num());
    for (const std::string& d : {v["format"]["duration"].as_str(), stream["duration"].as_str()})
      if (info.duration <= 0 && !d.empty()) info.duration = std::strtod(d.c_str(), nullptr);
  } catch (const std::exception&) {
    error = "ffprobe gave no video stream";
    return false;
  }
  if (info.width <= 0 || info.height <= 0) {
    error = "it has no video stream";
    return false;
  }
  return true;
}

ToolResult read_video(const std::string& full, const std::string& shown, const Value& in, const ToolContext& ctx) {
  for (const char* key : {"start", "end", "frames"})
    if (in.find(key) && !in[key].is_number()) return fail(std::string(key) + " must be a number");
  const Tools tools;
  if (!tools.has(tools.ffmpeg) || !tools.has(tools.ffprobe))
    return fail("Reading a video needs ffmpeg and ffprobe, which aren't installed (brew install ffmpeg, or apt "
                "install ffmpeg). Ask the user to install them, or to describe the video.");
  VideoInfo info;
  std::string error;
  if (!probe(tools, full, ctx, info, error)) return fail(shown + ": " + error);
  const double length = info.duration > 0 ? info.duration : 0;
  const double start = std::max(0., in["start"].as_num(0));
  double end = in.find("end") ? in["end"].as_num() : length;
  if (length > 0) end = std::min(end, length);
  if (length > 0 && start >= length)
    return fail("start " + seconds(start) + " s is past the end of " + shown + " (" + seconds(length) + " s)");
  const int frames = std::clamp(static_cast<int>(in["frames"].as_num(kDefaultFrames)), 1, kMaxFrames);
  if (frames > 1 && end <= start) return fail("end must be after start");

  const int cols = frames == 1 ? 1 : std::min(frames, 4), rows = (frames + cols - 1) / cols;
  const int cell = kMaxImageSide / std::max(cols, rows);
  const std::string box = frames == 1 ? std::to_string(kMaxImageSide) : std::to_string(cell);
  TempDir dir;
  if (dir.path.empty()) return fail("couldn't make a temporary folder for the frames");
  std::vector<double> at;
  for (int k = 0; k < frames; ++k) {
    if (ctx.cancel && ctx.cancel->load()) return fail("Read cancelled");
    const double t = frames == 1 ? start : start + (k + 0.5) * (end - start) / frames;
    char name[32];
    std::snprintf(name, sizeof name, "f%02zu.png", at.size());
    if (!run_ok({tools.ffmpeg, "-v", "error", "-nostdin", "-ss", seconds(t), "-i", full, "-frames:v", "1", "-vf",
                 "scale=w=" + box + ":h=" + box + ":force_original_aspect_ratio=decrease", "-y",
                 (dir.path / name).string()}, ctx) || !fs::exists(dir.path / name))
      continue;
    at.push_back(t);
  }
  if (at.empty()) return fail("ffmpeg couldn't take a frame from " + shown);

  fs::path image = dir.path / "f00.png";
  if (at.size() > 1) {
    const int c = std::min<int>(static_cast<int>(at.size()), cols), r = (static_cast<int>(at.size()) + c - 1) / c;
    image = dir.path / "sheet.jpg";
    if (!run_ok({tools.ffmpeg, "-v", "error", "-nostdin", "-framerate", "1", "-i", (dir.path / "f%02d.png").string(),
                 "-vf", "tile=" + std::to_string(c) + "x" + std::to_string(r) + ":padding=4:color=white",
                 "-frames:v", "1", "-q:v", "3", "-y", image.string()}, ctx))
      return fail("ffmpeg couldn't put the frames of " + shown + " together");
  }
  std::string data;
  if (!read_all(image.string(), data, error)) return fail(error);
  std::string text = shown + ": video, " + pixels(info.width, info.height) +
                     (length > 0 ? ", " + seconds(length) + " s" : std::string()) + ". ";
  if (at.size() == 1) {
    text += "Frame at " + seconds(at[0]) + " s.";
  } else {
    text += std::to_string(at.size()) + " frames, left to right then top to bottom, at";
    for (double t : at) text += " " + seconds(t);
    text += " s. Use start and end to look closer, or frames: 1 for one frame at full size.";
  }
  return image_result(text, data, image.extension() == ".jpg" ? "image/jpeg" : "image/png");
}
}  // namespace

MediaKind media_kind(std::string_view head, const std::string& path) {
  if (image_mime(head)) return MediaKind::Image;
  if (head.starts_with("\x1A\x45\xDF\xA3")) return MediaKind::Video;  // Matroska, WebM
  if (head.size() >= 12 && head.starts_with("RIFF") && head.substr(8, 3) == "AVI") return MediaKind::Video;
  if (head.size() >= 12 && head.substr(4, 4) == "ftyp") {
    const auto brand = head.substr(8, 4);
    // HEIF and AVIF are still images in the same container.
    if (brand == "heic" || brand == "heix" || brand == "mif1" || brand == "avif" || brand == "msf1") return MediaKind::None;
    return MediaKind::Video;
  }
  const std::string ext = lower_extension(path);
  for (const char* v : {".mp4", ".m4v", ".mov", ".webm", ".mkv", ".avi", ".mpg", ".mpeg", ".3gp"})
    if (ext == v) return MediaKind::Video;
  return MediaKind::None;
}

bool image_size(std::string_view d, int& width, int& height) {
  width = height = 0;
  if (d.starts_with("\x89PNG") && d.size() >= 24) {
    width = static_cast<int>(be32(d, 16));
    height = static_cast<int>(be32(d, 20));
  } else if (d.starts_with("GIF8") && d.size() >= 10) {
    width = static_cast<int>(le16(d, 6));
    height = static_cast<int>(le16(d, 8));
  } else if (d.size() >= 30 && d.starts_with("RIFF") && d.substr(8, 4) == "WEBP") {
    const auto chunk = d.substr(12, 4);
    if (chunk == "VP8 ") {
      width = static_cast<int>(le16(d, 26) & 0x3FFF);
      height = static_cast<int>(le16(d, 28) & 0x3FFF);
    } else if (chunk == "VP8L") {
      const auto b = [&](size_t i) { return static_cast<unsigned>(static_cast<unsigned char>(d[21 + i])); };
      width = static_cast<int>(1 + (((b(1) & 0x3F) << 8) | b(0)));
      height = static_cast<int>(1 + (((b(3) & 0xF) << 10) | (b(2) << 2) | ((b(1) & 0xC0) >> 6)));
    } else if (chunk == "VP8X") {
      width = static_cast<int>(1 + le24(d, 24));
      height = static_cast<int>(1 + le24(d, 27));
    }
  } else if (d.starts_with("\xFF\xD8")) {
    size_t at = 2;
    while (at + 9 < d.size()) {
      if (static_cast<unsigned char>(d[at]) != 0xFF) return false;
      const unsigned char marker = static_cast<unsigned char>(d[at + 1]);
      if (marker == 0xFF) { ++at; continue; }
      const size_t length = be16(d, at + 2);
      const bool frame = marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC;
      if (frame) {
        height = static_cast<int>(be16(d, at + 5));
        width = static_cast<int>(be16(d, at + 7));
        break;
      }
      at += 2 + length;
    }
  }
  return width > 0 && height > 0;
}

std::string base64(std::string_view data) {
  static constexpr char kDigits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve((data.size() + 2) / 3 * 4);
  size_t i = 0;
  for (; i + 2 < data.size(); i += 3) {
    const unsigned n = (static_cast<unsigned char>(data[i]) << 16) | (static_cast<unsigned char>(data[i + 1]) << 8) |
                       static_cast<unsigned char>(data[i + 2]);
    out += {kDigits[n >> 18], kDigits[(n >> 12) & 63], kDigits[(n >> 6) & 63], kDigits[n & 63]};
  }
  if (i < data.size()) {
    unsigned n = static_cast<unsigned char>(data[i]) << 16;
    if (i + 1 < data.size()) n |= static_cast<unsigned char>(data[i + 1]) << 8;
    out += kDigits[n >> 18];
    out += kDigits[(n >> 12) & 63];
    out += i + 1 < data.size() ? kDigits[(n >> 6) & 63] : '=';
    out += '=';
  }
  return out;
}

ToolResult read_media(MediaKind kind, const std::string& full, const std::string& shown, const Value& in,
                      const ToolContext& ctx) {
  for (const char* key : {"offset", "limit", "outline", "symbol"})
    if (in.find(key)) return fail(std::string(key) + " is for text files; " + shown + " is " +
                                  (kind == MediaKind::Image ? "an image" : "a video"));
  return kind == MediaKind::Image ? read_image(full, shown, ctx) : read_video(full, shown, in, ctx);
}
}  // namespace ax
