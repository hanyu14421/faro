// Faro — minimal INI reader (systemd-style sections).
// SPDX-License-Identifier: MIT
#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace faro {

struct IniEntry {
    int line = 0;
    std::string section;
    std::string key;
    std::string value;
};

struct IniProblem {
    int line = 0;
    std::string message;
};

struct Ini {
    std::vector<IniEntry> entries;
    std::vector<IniProblem> problems;

    std::vector<std::string> values(const std::string &section, const std::string &key) const;
    const std::string *first(const std::string &section, const std::string &key) const;
};

Ini parse_ini(std::string_view text);

}  // namespace faro
