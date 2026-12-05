// Faro — OnCalendar subset: validation and next-fire computation.
// SPDX-License-Identifier: MIT
#pragma once

#include <ctime>
#include <string>

namespace faro {

// True when every OnCalendar expression is inside the supported subset.
bool timer_calendar_valid(const std::string &spec, std::string &err);

// Next occurrence strictly after `base`. Returns false on a bad expression.
bool timer_calendar_next(const std::string &spec, time_t base, time_t &out,
                         std::string &err);

}  // namespace faro
