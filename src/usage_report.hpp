// `serane usage`: totals per day and model, from the log of every request.
#pragma once

#include <cstdint>
#include <string>

namespace ax {

class Term;

// Returns the exit status. `log` is the usage log ("" if it is off).
int print_usage_report(const std::string& log, Term& term);

}  // namespace ax
