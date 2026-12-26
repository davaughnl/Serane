// read_file on images and videos: what kind a file is, its size, scaling, and video contact sheets.
#include "media.hpp"
#include "rpc.hpp"
#include "run_process.hpp"
#include "tools.hpp"

#include <unistd.h>
#include <filesystem>
#include <initializer_list>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace ax;
namespace fs = std::filesystem;
using namespace std::string_literals;

namespace {

void check(bool ok, const std::string& message) {
  if (!ok) throw std::runtime_error(message);
}

bool mentions(const ToolResult& r, const char* part) { return r.text.find(part) != std::string::npos; }
const json::Value& image_of(const ToolResult& r) { return r.content.at(1); }

// A scratch folder that ffmpeg fills and read_file reads from.
class MediaFolder {
 public:
  MediaFolder() {
    char name[] = "/tmp/serane_media_XXXXXX";
    dir_ = fs::canonical(mkdtemp(name)).string();
  }
  ~MediaFolder() {
    std::error_code ec;
    fs::remove_all(dir_, ec);
  }
  MediaFolder(const MediaFolder&) = delete;

  // Renders lavfi `source` into `file`.
  bool render(const std::string& source, std::initializer_list<const char*> options, const char* file) const {
    std::vector<std::string> args = {which("ffmpeg"), "-v", "error", "-nostdin", "-y", "-f", "lavfi", "-i", source};
    args.insert(args.end(), options.begin(), options.end());
    args.push_back(file);
    return run_process(args, dir_, 60000).code == 0;
  }

  ToolResult read(const char* input) const { return run_tool("read_file", json::parse(input), ToolContext{dir_, nullptr}); }

 private:
  std::string dir_;
};

// Says so and returns false when one of the tools isn't installed.
bool installed(std::initializer_list<const char*> tools, const char* skipped) {
  for (const char* tool : tools) {
    if (fs::path(which(tool)).is_absolute()) continue;
    std::cout << "skipped " << skipped << ": no ffmpeg\n";
    return false;
  }
  return true;
}

void test_base64() {
  const std::pair<const char*, const char*> padded[] = {
      {"", ""}, {"f", "Zg=="}, {"fo", "Zm8="}, {"foo", "Zm9v"}, {"foob", "Zm9vYg=="}};
  for (const auto& [plain, encoded] : padded) check(base64(plain) == encoded, "base64 pads like the APIs expect");
}

const std::string kPng = "\x89PNG\r\n\x1a\n" + "\0\0\0\rIHDR"s + "\0\0\x07\x80\0\0\x04\x38"s;

void test_sizes() {
  int w = 0, h = 0;
  check(image_size(kPng, w, h) && w == 1920 && h == 1080, "PNG size from its header");
  check(image_size("GIF89a\x40\x01\xf0\x00"s, w, h) && w == 320 && h == 240, "GIF size");
}

void test_kinds() {
  struct Sample {
    std::string bytes;
    const char* name;
    MediaKind kind;
    const char* why;
  };
  const Sample samples[] = {
      {kPng, "a.dat", MediaKind::Image, "images are found by their bytes, whatever the name"},
      {"plain text", "clip.MOV", MediaKind::Video, "videos are found by their extension too"},
      {"\0\0\0\x18" "ftypheic"s, "x.heic", MediaKind::None, "HEIC isn't a video"},
      {"\0\0\0\x18" "ftypisom"s, "x.bin", MediaKind::Video, "MP4 by its bytes"},
      {"int main() {}", "main.cpp", MediaKind::None, "text stays text"},
  };
  for (const Sample& s : samples) check(media_kind(s.bytes, s.name) == s.kind, s.why);
}

void test_images() {
  if (!installed({"ffmpeg"}, "image scaling")) return;
  const MediaFolder folder;
  check(folder.render("testsrc=size=320x240", {"-frames:v", "1"}, "small.png") &&
            folder.render("testsrc=size=4000x3000", {"-frames:v", "1"}, "big.png"),
        "make test images");
  const ToolResult small = folder.read(R"({"path":"small.png"})");
  check(!small.is_error && small.text == "small.png (320x240)" &&
            image_of(small)["source"]["media_type"].as_str() == "image/png",
        "a small image is sent as it is: " + small.text);
  const ToolResult big = folder.read(R"({"path":"big.png"})");
  check(!big.is_error && mentions(big, "4000x3000, shown at 1568x1176"), "a big one is scaled: " + big.text);
  const ToolResult offset = folder.read(R"({"path":"small.png","offset":3})");
  check(offset.is_error && mentions(offset, "for text files"), "text options are refused for images");
}

void check_contact_sheet(const MediaFolder& folder) {
  const ToolResult r = folder.read(R"({"path":"clip.mp4"})");
  const std::string sheet = r.is_error ? "" : image_of(r)["source"]["data"].as_str();
  check(!r.is_error && mentions(r, "video, 640x360, 4.00 s. 8 frames"), "a contact sheet: " + r.text);
  check(r.content.size() == 2 && image_of(r)["source"]["media_type"].as_str() == "image/jpeg" && !sheet.empty(),
        "the sheet is one image");
}

// start, end and frames narrow what is sampled.
void check_parts(const MediaFolder& folder) {
  const ToolResult range = folder.read(R"({"path":"clip.mp4","start":1,"end":2,"frames":2})");
  check(!range.is_error && mentions(range, "2 frames") && mentions(range, " at 1.25 1.75 s"),
        "start, end and frames pick the part: " + range.text);
  const ToolResult one = folder.read(R"({"path":"clip.mp4","start":3,"frames":1})");
  check(!one.is_error && mentions(one, "Frame at 3.00 s"), "one frame: " + one.text);
  const ToolResult late = folder.read(R"({"path":"clip.mp4","start":9})");
  check(late.is_error && mentions(late, "past the end"), "a start past the end says so: " + late.text);
}

void test_videos() {
  if (!installed({"ffmpeg", "ffprobe"}, "videos")) return;
  const MediaFolder folder;
  check(folder.render("testsrc=size=640x360:rate=10:duration=4", {"-pix_fmt", "yuv420p"}, "clip.mp4"), "make a test video");
  check_contact_sheet(folder);
  check_parts(folder);
}

}  // namespace

int main() {
  try {
    for (auto* test : {test_base64, test_sizes, test_kinds, test_images, test_videos}) test();
  } catch (const std::exception& e) {
    std::cerr << "FAIL: " << e.what() << "\n";
    return 1;
  }
  std::cout << "media tests passed\n";
}
