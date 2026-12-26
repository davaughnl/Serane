#include "media.hpp"

#include "file_io.hpp"
#include "rpc.hpp"
#include "run_process.hpp"
#include "util.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <optional>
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

// The `n` bytes at `at` as a number.
unsigned big_endian(std::string_view d, size_t at, int n) {
  unsigned value = 0;
  for (int i = 0; i < n; ++i) value = value << 8 | static_cast<unsigned char>(d[at + i]);
  return value;
}
unsigned little_endian(std::string_view d, size_t at, int n) {
  unsigned value = 0;
  while (n--) value = value << 8 | static_cast<unsigned char>(d[at + n]);
  return value;
}

bool is_riff(std::string_view d, std::string_view form) {
  return d.size() >= 12 && d.starts_with("RIFF") && d.substr(8, form.size()) == form;
}

const char* image_mime(std::string_view d) {
  if (d.starts_with("\x89PNG")) return "image/png";
  if (d.starts_with("\xFF\xD8\xFF")) return "image/jpeg";
  if (d.starts_with("GIF8")) return "image/gif";
  return is_riff(d, "WEBP") ? "image/webp" : nullptr;
}

// --- Dimensions, from each format's header. A size that isn't found is left as it was.

void set_size(unsigned w, unsigned h, int& width, int& height) {
  width = static_cast<int>(w);
  height = static_cast<int>(h);
}

void webp_size(std::string_view d, int& width, int& height) {
  const auto chunk = d.substr(12, 4);
  if (chunk == "VP8 ") {
    set_size(little_endian(d, 26, 2) & 0x3FFF, little_endian(d, 28, 2) & 0x3FFF, width, height);
  } else if (chunk == "VP8L") {
    const unsigned bits = little_endian(d, 21, 4);  // 14 bits of width - 1, then 14 of height - 1
    set_size(1 + (bits & 0x3FFF), 1 + (bits >> 14 & 0x3FFF), width, height);
  } else if (chunk == "VP8X") {
    set_size(1 + little_endian(d, 24, 3), 1 + little_endian(d, 27, 3), width, height);
  }
}

// The start-of-frame markers, which carry the size; the others in their range don't.
bool is_frame_marker(unsigned char marker) {
  return marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC;
}

// Walks the segments up to the first frame.
void jpeg_size(std::string_view d, int& width, int& height) {
  for (size_t at = 2; at + 9 < d.size();) {
    if (static_cast<unsigned char>(d[at]) != 0xFF) return;
    const auto marker = static_cast<unsigned char>(d[at + 1]);
    if (marker == 0xFF) {  // padding
      ++at;
    } else if (is_frame_marker(marker)) {
      return set_size(big_endian(d, at + 7, 2), big_endian(d, at + 5, 2), width, height);
    } else {
      at += 2 + big_endian(d, at + 2, 2);
    }
  }
}

// A temporary folder, removed with this.
struct TempDir {
  fs::path path;
  TempDir() {
    std::string pattern = (fs::temp_directory_path() / "serane-media-XXXXXX").string();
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

// The ffmpeg filter that scales to fit within side x side.
std::string fit(int side) {
  const std::string s = std::to_string(side);
  return "scale=w=" + s + ":h=" + s + ":force_original_aspect_ratio=decrease";
}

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
  if (tools.has(tools.ffmpeg)) {
    std::vector<std::string> argv{tools.ffmpeg, "-v", "error", "-nostdin", "-i", in, "-frames:v", "1", "-vf", fit(side)};
    if (jpeg) argv.insert(argv.end(), {"-q:v", "3"});
    argv.insert(argv.end(), {"-y", out.string()});
    if (run_ok(argv, ctx)) return true;
  }
  return tools.has(tools.sips) && run_ok({tools.sips, "-Z", std::to_string(side), "-s", "format", jpeg ? "jpeg" : "png",
                                          in, "--out", out.string()}, ctx);
}

// --- Images

struct Image {
  std::string data;
  const char* mime = nullptr;
  int width = 0, height = 0;
  bool sized = false, animated_gif = false;

  int longest() const { return std::max(width, height); }
  std::string size() const { return sized ? pixels(width, height) : "unknown size"; }
  bool fits_as_it_is() const {
    return sized && longest() <= kMaxImageSide && data.size() <= kMaxSendBytes && !animated_gif;
  }
};

// Sends a smaller copy of an image that can't go as it is. No result if no tool could make one.
std::optional<ToolResult> send_scaled(const Image& image, const std::string& full, const std::string& shown,
                                      const ToolContext& ctx) {
  const Tools tools;
  const TempDir dir;
  if (dir.path.empty()) return fail("couldn't make a temporary folder to scale " + shown);
  // Photos stay JPEG; screenshots and drawings keep PNG's sharp edges unless that is still too big.
  const std::string_view mime = image.mime;
  const bool photo = mime == "image/jpeg" || mime == "image/webp";
  for (const bool jpeg : {photo, true}) {
    const fs::path out = dir.path / (jpeg ? "image.jpg" : "image.png");
    if (!shrink(tools, full, out, kMaxImageSide, jpeg, ctx)) break;
    std::string small, error;
    if (!read_all(out.string(), small, error)) return fail(error);
    if (small.size() > kMaxSendBytes) {
      if (!jpeg) continue;
      return fail(shown + " is still too large to show after scaling it down");
    }
    int width = 0, height = 0;
    image_size(small, width, height);
    std::string text = shown + " (" + image.size() + ", shown at " + pixels(width, height) + ")";
    if (image.animated_gif) text += ", first frame of an animated GIF";
    return image_result(text, small, jpeg ? "image/jpeg" : "image/png");
  }
  return std::nullopt;
}

ToolResult read_image(const std::string& full, const std::string& shown, const ToolContext& ctx) {
  Image image;
  std::string error;
  if (!read_all(full, image.data, error)) return fail(error);
  image.mime = image_mime(image.data);
  if (!image.mime) return fail("not a PNG, JPEG, GIF or WebP image: " + shown);
  image.sized = image_size(image.data, image.width, image.height);
  image.animated_gif = std::string_view(image.mime) == "image/gif" && image.data.find("NETSCAPE2.0") != std::string::npos;
  if (image.fits_as_it_is()) return image_result(shown + " (" + image.size() + ")", image.data, image.mime);

  if (auto scaled = send_scaled(image, full, shown, ctx)) return *std::move(scaled);
  if (image.data.size() <= kMaxSendBytes && !(image.sized && image.longest() > 8000))
    return image_result(shown + " (" + image.size() + ", at full size: install ffmpeg to scale large images)", image.data,
                        image.mime);
  return fail(shown + " (" + image.size() + ") is too large to show. Install ffmpeg to scale it down.");
}

// --- Videos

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

// The part of a video to look at, and with how many frames.
struct Sampling {
  double start = 0, end = 0;
  int frames = kDefaultFrames;

  // The middle of each of `frames` equal stretches, or for one frame the start.
  double time(int k) const { return frames == 1 ? start : start + (k + 0.5) * (end - start) / frames; }
  int columns() const { return std::min(frames, 4); }
  int rows() const { return (frames + columns() - 1) / columns(); }
};

bool choose_sampling(const Value& in, double length, const std::string& shown, Sampling& out, std::string& error) {
  out.start = std::max(0., in["start"].as_num(0));
  out.end = in.find("end") ? in["end"].as_num() : length;
  if (length > 0) out.end = std::min(out.end, length);
  if (length > 0 && out.start >= length) {
    error = "start " + seconds(out.start) + " s is past the end of " + shown + " (" + seconds(length) + " s)";
    return false;
  }
  out.frames = std::clamp(static_cast<int>(in["frames"].as_num(kDefaultFrames)), 1, kMaxFrames);
  if (out.frames > 1 && out.end <= out.start) {
    error = "end must be after start";
    return false;
  }
  return true;
}

std::string frame_name(size_t n) {
  char name[32];
  std::snprintf(name, sizeof name, "f%02zu.png", n);
  return name;
}

// Writes the frames that can be had into `dir`, numbered without gaps, and returns their times. False if cancelled.
bool take_frames(const Tools& tools, const std::string& full, const Sampling& sampling, const fs::path& dir,
                 const ToolContext& ctx, std::vector<double>& at) {
  const std::string scale = fit(kMaxImageSide / std::max(sampling.columns(), sampling.rows()));
  for (int k = 0; k < sampling.frames; ++k) {
    if (ctx.cancel && ctx.cancel->load()) return false;
    const double t = sampling.time(k);
    const fs::path frame = dir / frame_name(at.size());
    if (run_ok({tools.ffmpeg, "-v", "error", "-nostdin", "-ss", seconds(t), "-i", full, "-frames:v", "1", "-vf", scale,
                "-y", frame.string()}, ctx) && fs::exists(frame))
      at.push_back(t);
  }
  return true;
}

// Puts `count` frames on one sheet, at most `columns` wide.
bool tile(const Tools& tools, const fs::path& dir, int count, int columns, const fs::path& sheet, const ToolContext& ctx) {
  const int c = std::min(count, columns), r = (count + c - 1) / c;
  return run_ok({tools.ffmpeg, "-v", "error", "-nostdin", "-framerate", "1", "-i", (dir / "f%02d.png").string(), "-vf",
                 "tile=" + std::to_string(c) + "x" + std::to_string(r) + ":padding=4:color=white", "-frames:v", "1",
                 "-q:v", "3", "-y", sheet.string()}, ctx);
}

std::string caption(const std::string& shown, const VideoInfo& info, double length, const std::vector<double>& at) {
  std::string text = shown + ": video, " + pixels(info.width, info.height) +
                     (length > 0 ? ", " + seconds(length) + " s" : std::string()) + ". ";
  if (at.size() == 1) return text + "Frame at " + seconds(at[0]) + " s.";
  text += std::to_string(at.size()) + " frames, left to right then top to bottom, at";
  for (double t : at) text += " " + seconds(t);
  return text + " s. Use start and end to look closer, or frames: 1 for one frame at full size.";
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
  const double length = std::max(0., info.duration);
  Sampling sampling;
  if (!choose_sampling(in, length, shown, sampling, error)) return fail(error);

  const TempDir dir;
  if (dir.path.empty()) return fail("couldn't make a temporary folder for the frames");
  std::vector<double> at;
  if (!take_frames(tools, full, sampling, dir.path, ctx, at)) return fail("Read cancelled");
  if (at.empty()) return fail("ffmpeg couldn't take a frame from " + shown);

  const bool sheet = at.size() > 1;
  const fs::path image = dir.path / (sheet ? "sheet.jpg" : "f00.png");
  if (sheet && !tile(tools, dir.path, static_cast<int>(at.size()), sampling.columns(), image, ctx))
    return fail("ffmpeg couldn't put the frames of " + shown + " together");
  std::string data;
  if (!read_all(image.string(), data, error)) return fail(error);
  return image_result(caption(shown, info, length, at), data, sheet ? "image/jpeg" : "image/png");
}

// Containers that hold moving pictures, told by their first bytes.
bool starts_like_video(std::string_view head) {
  if (head.starts_with("\x1A\x45\xDF\xA3") || is_riff(head, "AVI")) return true;  // Matroska, WebM, AVI
  return head.size() >= 12 && head.substr(4, 4) == "ftyp";
}

// HEIF and AVIF are still images in the same container as MP4.
bool is_still_brand(std::string_view head) {
  if (head.size() < 12 || head.substr(4, 4) != "ftyp") return false;
  const auto brand = head.substr(8, 4);
  return brand == "heic" || brand == "heix" || brand == "mif1" || brand == "avif" || brand == "msf1";
}

}  // namespace

MediaKind media_kind(std::string_view head, const std::string& path) {
  if (image_mime(head)) return MediaKind::Image;
  if (is_still_brand(head)) return MediaKind::None;
  if (starts_like_video(head)) return MediaKind::Video;
  const std::string ext = lower_extension(path);
  for (const char* v : {".mp4", ".m4v", ".mov", ".webm", ".mkv", ".avi", ".mpg", ".mpeg", ".3gp"})
    if (ext == v) return MediaKind::Video;
  return MediaKind::None;
}

bool image_size(std::string_view d, int& width, int& height) {
  width = height = 0;
  if (d.starts_with("\x89PNG") && d.size() >= 24)
    set_size(big_endian(d, 16, 4), big_endian(d, 20, 4), width, height);
  else if (d.starts_with("GIF8") && d.size() >= 10)
    set_size(little_endian(d, 6, 2), little_endian(d, 8, 2), width, height);
  else if (d.size() >= 30 && is_riff(d, "WEBP"))
    webp_size(d, width, height);
  else if (d.starts_with("\xFF\xD8"))
    jpeg_size(d, width, height);
  return width > 0 && height > 0;
}

std::string base64(std::string_view data) {
  static constexpr char kDigits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve((data.size() + 2) / 3 * 4);
  for (size_t i = 0; i < data.size(); i += 3) {
    const size_t bytes = std::min<size_t>(3, data.size() - i);
    const unsigned n = big_endian(data, i, static_cast<int>(bytes)) << (8 * (3 - bytes));
    out += {kDigits[n >> 18], kDigits[(n >> 12) & 63], bytes > 1 ? kDigits[(n >> 6) & 63] : '=',
            bytes > 2 ? kDigits[n & 63] : '='};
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
