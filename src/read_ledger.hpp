// Which files the model has read, and which lines of them (SPEC.md, F2b and the write_file guard).
// write_file may only replace a file the model has read all of, unchanged since. Lines it read before,
// from a file that hasn't changed, aren't shown again. Files that change outside its tools are
// published as ReadStale events. All of this works with notes turned off.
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

  // Why this call must not run ("" if it may): see Feedback::refuse_write.
  std::string refuse_write(const std::string& name, const json::Value& input) const;
  // Before a read_file of abs_path, so a change while it runs isn't missed.
  void before_read(const std::string& abs_path) { read_stamp_ = stamp_of(abs_path); }
  // After a successful read_file. With notes, lines already shown are replaced by a short note;
  // returns true then (see Feedback::repeated).
  bool after_read(const std::string& abs_path, ToolResult& result, bool notes);
  // After the model's own successful write_file / edit_file of abs_path.
  void after_write(const std::string& abs_path, bool whole_file, const std::string& digest);
  bool seen(const std::string& abs_path) const;  // read all of it, unchanged since
  // Files read that changed since, oldest knowledge first: each is reported once, as a ReadStale event.
  std::vector<std::string> take_stale();
  // A call changed abs_path. Returns whether the model had read it: it must read it again then.
  bool touched(const std::string& abs_path);

  void forget_content();  // the model can no longer see what it read
  void forget_content(const std::string& abs_path);
  void clear();

 private:
  // Why the file at path must not be replaced whole; `instead` says what to do then.
  std::string refuse_replace(const std::string& path, const std::string& instead) const;
  struct Read {
    FileStamp stamp;
    bool stale = false;  // changed since, already reported
    bool seen = false;   // all of it read, and not changed since except by the model: write_file may replace it
    std::map<long, long> lines = {};  // until then, the ranges of lines read (first -> last)
    long total = 0;                   // how many lines it has
    long cut_line = 0;                // a line too long for read_file to show in full
    std::string digest;
  };
  std::string rel(const std::string& abs) const { return relative_path(cwd_, abs); }

  std::string cwd_;
  EventBus* bus_;
  std::map<std::string, Read> reads_;  // abs path -> stamp when last read or written by the model
  FileStamp read_stamp_;
  std::string not_shown_;  // the last read that wasn't shown because it was already, as path:first-last
};

}  // namespace ax
