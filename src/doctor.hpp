// `serane doctor`: an offline, read-only check of the install, providers, config and terminal.
#pragma once

#include <string>
#include <vector>

namespace ax {

struct DoctorOptions {
  bool json = false;
  bool online = false;  // also ask the release host whether a newer version is out
  bool strict = false;  // warnings fail too
};

struct DoctorCheck {
  std::string id;
  std::string status;  // ok | warn | fail | info
  std::string detail;
  std::string hint;  // "" if there is nothing to do
};

// Every check, in display order. Names and connection kinds only: never a key value.
std::vector<DoctorCheck> doctor_checks(const DoctorOptions& options);
std::string doctor_json(const std::vector<DoctorCheck>& checks);
int doctor_exit_code(const std::vector<DoctorCheck>& checks, bool strict);

// Parses --json/--online/--strict. Exit status: 0, 1 (a check failed), or 2 (usage).
int run_doctor(const std::vector<std::string>& args);

}  // namespace ax
