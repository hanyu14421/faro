// Faro — control command parsing helpers.
// SPDX-License-Identifier: MIT
#pragma once

#include <string>

#include "ipc/json.hpp"
#include "manager/manager.hpp"

namespace faro {
namespace detail {

int signal_from_text(const std::string &text);
bool action_from(const Fields &f, const std::string &cmd, ShutdownAction &out);
bool is_read_only(const std::string &cmd);

}  // namespace detail
}  // namespace faro
