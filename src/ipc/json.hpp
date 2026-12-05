// Faro — minimal JSON helpers for the line-based control protocol.
// SPDX-License-Identifier: MIT
#pragma once

#include <initializer_list>
#include <map>
#include <string>
#include <string_view>
#include <utility>

namespace faro {

using Fields = std::map<std::string, std::string>;

// Parses one flat JSON object: {"k":"v","n":123,"b":true}.
// Nested values are not supported; unknown value types are kept as literal text.
bool parse_object(std::string_view line, Fields &out);

std::string quote(std::string_view s);

std::string make_object(std::initializer_list<std::pair<std::string, std::string>> kv);

}  // namespace faro
