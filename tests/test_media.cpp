// read_file on images and videos: what kind a file is, its size, scaling, and video contact sheets.
#include "media.hpp"
#include "rpc.hpp"
#include "run_process.hpp"
#include "tools.hpp"

#include <unistd.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

using namespace ax;
namespace fs = std::filesystem;

static void check(bool ok, const std::string& message) {
  if (!ok) throw std::runtime_error(message);
}

struct Folder {
  std::string dir;
  Folder() {
    char name[] = "/tmp/pikachu_media_XXXXXX";
    dir = fs::canonical(mkdtemp(name)).string();
  }
  ~Folder() {
    std::error_code ec;
    fs::remove_all(dir, ec);
  }
};

static bool have(const char* tool) { return fs::path(which(tool)).is_absolute(); }

static bool ffmpeg(const std::string& dir, std::vector<std::string> args) {
  args.insert(args.begin(), {which("ffmpeg"), "-v", "error", "-nostdin", "-y"});
  return run_process(args, dir, 60000).code == 0;
}

static ToolResult read(const std::string& dir, json::Value input) {
  return run_tool("read_file", input, ToolContext{dir, nullptr});
}

static const json::Value& image_of(const ToolResult& r) { return r.content.at(1); }

static void test_headers() {
  check(base64("") == "" && base64("f") == "Zg==" && base64("fo") == "Zm8=" && base64("foo") == "Zm9v" &&
            base64("foob") == "Zm9vYg==",
        "base64 pads like the APIs expect");
  int w = 0, h = 0;
  std::string png = "\x89PNG\r\n\x1a\n" + std::string("\0\0\0\rIHDR", 8) + std::string("\0\0\x07\x80\0\0\x04\x38", 8);
  check(image_size(png, w, h) && w == 1920 && h == 1080, "PNG size from its header");
  check(image_size(std::string("GIF89a\x40\x01\xf0\x00", 10), w, h) && w == 320 && h == 240, "GIF size");
  check(media_kind(png, "a.dat") == MediaKind::Image, "images are found by their bytes, whatever the name");
  check(media_kind("plain text", "clip.MOV") == MediaKind::Video, "videos are found by their extension too");
  check(media_kind(std::string("\0\0\0\x18" "ftypheic", 12), "x.heic") == MediaKind::None, "HEIC isn't a video");
  check(media_kind(std::string("\0\0\0\x18" "ftypisom", 12), "x.bin") == MediaKind::Video, "MP4 by its bytes");
  check(media_kind("int main() {}", "main.cpp") == MediaKind::None, "text stays text");
}

static void test_images() {
  if (!have("ffmpeg")) {
    std::cout << "skipped image scaling: no ffmpeg\n";
    return;
  }
  Folder f;
  check(ffmpeg(f.dir, {"-f", "lavfi", "-i", "testsrc=size=320x240", "-frames:v", "1", "small.png"}) &&
            ffmpeg(f.dir, {"-f", "lavfi", "-i", "testsrc=size=4000x3000", "-frames:v", "1", "big.png"}),
        "make test images");
  ToolResult r = read(f.dir, json::parse(R"({"path":"small.png"})"));
  check(!r.is_error && r.text == "small.png (320x240)" && image_of(r)["source"]["media_type"].as_str() == "image/png",
        "a small image is sent as it is: " + r.text);
  r = read(f.dir, json::parse(R"({"path":"big.png"})"));
  check(!r.is_error && r.text.find("4000x3000, shown at 1568x1176") != std::string::npos, "a big one is scaled: " + r.text);
  r = read(f.dir, json::parse(R"({"path":"small.png","offset":3})"));
  check(r.is_error && r.text.find("for text files") != std::string::npos, "text options are refused for images");
}

static void test_videos() {
  if (!have("ffmpeg") || !have("ffprobe")) {
    std::cout << "skipped videos: no ffmpeg\n";
    return;
  }
  Folder f;
  check(ffmpeg(f.dir, {"-f", "lavfi", "-i", "testsrc=size=640x360:rate=10:duration=4", "-pix_fmt", "yuv420p", "clip.mp4"}),
        "make a test video");
  ToolResult r = read(f.dir, json::parse(R"({"path":"clip.mp4"})"));
  const std::string sheet = r.is_error ? "" : image_of(r)["source"]["data"].as_str();
  check(!r.is_error && r.text.find("video, 640x360, 4.00 s. 8 frames") != std::string::npos, "a contact sheet: " + r.text);
  check(r.content.size() == 2 && image_of(r)["source"]["media_type"].as_str() == "image/jpeg" && !sheet.empty(),
        "the sheet is one image");
  r = read(f.dir, json::parse(R"({"path":"clip.mp4","start":1,"end":2,"frames":2})"));
  check(!r.is_error && r.text.find("2 frames") != std::string::npos && r.text.find(" at 1.25 1.75 s") != std::string::npos,
        "start, end and frames pick the part: " + r.text);
  r = read(f.dir, json::parse(R"({"path":"clip.mp4","start":3,"frames":1})"));
  check(!r.is_error && r.text.find("Frame at 3.00 s") != std::string::npos, "one frame: " + r.text);
  r = read(f.dir, json::parse(R"({"path":"clip.mp4","start":9})"));
  check(r.is_error && r.text.find("past the end") != std::string::npos, "a start past the end says so: " + r.text);
}

int main() {
  try {
    test_headers();
    test_images();
    test_videos();
  } catch (const std::exception& e) {
    std::cerr << "FAIL: " << e.what() << "\n";
    return 1;
  }
  std::cout << "media tests passed\n";
  return 0;
}
