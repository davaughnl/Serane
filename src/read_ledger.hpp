// What the model has read (SPEC.md, F2b): write_file may replace only a file it has read all of, unchanged since,
// and unchanged lines aren't shown twice. All of this works with notes off.
#pragma once

#include <map>
#include <string>
#include <vector>

#include "events.hpp"
#include "json.hpp"
#include "tools.hpp"
#include "workspace.hpp"

namespace ax {

class ReadLedger {
 public:
  ReadLedger(std::string cwd, EventBus& bus) : cwd_(std::move(cwd)), bus_(&bus) {}

  // "" if this call may run: see Feedback::refuse_write.
  std::string refuse_write(const std::string& name, const json::Value& input) const;
  // Before a read_file, so a change while it runs isn't missed.
  void before_read(const std::string& abs_path) { read_stamp_ = stamp_of(abs_path); }
  // After a successful read_file. True if notes replaced lines already shown (see Feedback::repeated).
  bool after_read(const std::string& abs_path, ToolResult& result, bool notes);
  // After the model's own successful write_file or edit_file.
  void after_write(const std::string& abs_path, bool whole_file, const std::string& digest);
  bool seen(const std::string& abs_path) const;  // read in full, unchanged since
  // Read files changed since, each reported once, also as a ReadStale event.
  std::vector<std::string> take_stale();
  // A call changed abs_path. True if the model had read it and so must read it again.
  bool touched(const std::string& abs_path);

  void forget_content();  // the model can no longer see what it read
  void forget_content(const std::string& abs_path);
  void clear();

 private:
  struct Read {
    FileStamp stamp;
    bool stale = false;  // changed since, already reported
    bool seen = false;   // read in full and since changed only by the model: write_file may replace it
    std::map<long, long> lines = {};  // until then, the ranges read (first -> last)
    long total = 0;                   // lines in the file
    long cut_line = 0;                // a line too long for read_file to show in full
    std::string digest;

    void forget() {
      seen = false;
      lines.clear();
      total = cut_line = 0;
    }
  };
  // Why `path` must not be replaced whole, suggesting `instead`.
  std::string refuse_replace(const std::string& path, const std::string& instead) const;
  std::string rel(const std::string& abs) const { return relative_path(cwd_, abs); }

  std::string cwd_;
  EventBus* bus_;
  std::map<std::string, Read> reads_;  // by absolute path, as last read or written by the model
  FileStamp read_stamp_;
  std::string not_shown_;  // the last read withheld as already shown, as path:first-last
};

}  // namespace ax
