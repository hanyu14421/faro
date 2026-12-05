// Faro — minimal INI reader.
// SPDX-License-Identifier: MIT
#include "unit/ini.hpp"

namespace faro {
namespace {

std::string_view trim(std::string_view s)
{
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
        s.remove_suffix(1);
    }
    return s;
}

bool valid_key(std::string_view key)
{
    if (key.empty()) {
        return false;
    }
    for (char c : key) {
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
        if (!ok) {
            return false;
        }
    }
    return true;
}

}  // namespace

std::vector<std::string> Ini::values(const std::string &section, const std::string &key) const
{
    std::vector<std::string> out;

    for (const auto &e : entries) {
        if (e.section == section && e.key == key) {
            out.push_back(e.value);
        }
    }
    return out;
}

const std::string *Ini::first(const std::string &section, const std::string &key) const
{
    for (const auto &e : entries) {
        if (e.section == section && e.key == key) {
            return &e.value;
        }
    }
    return nullptr;
}

Ini parse_ini(std::string_view text)
{
    Ini ini;
    std::string section;
    int line_no = 0;
    size_t pos = 0;

    while (pos <= text.size()) {
        size_t end = text.find('\n', pos);
        std::string_view raw;

        if (end == std::string_view::npos) {
            raw = text.substr(pos);
            pos = text.size() + 1;
        } else {
            raw = text.substr(pos, end - pos);
            pos = end + 1;
        }
        line_no++;

        std::string_view line = trim(raw);
        if (line.empty() || line.front() == '#' || line.front() == ';') {
            continue;
        }
        if (line.front() == '[') {
            if (line.back() != ']') {
                ini.problems.push_back({line_no, "section header is not closed"});
                continue;
            }
            section.assign(trim(line.substr(1, line.size() - 2)));
            if (section.empty()) {
                ini.problems.push_back({line_no, "empty section name"});
            }
            continue;
        }

        size_t eq = line.find('=');
        if (eq == std::string_view::npos) {
            ini.problems.push_back({line_no, "expected key=value"});
            continue;
        }
        std::string_view key = trim(line.substr(0, eq));
        std::string_view value = trim(line.substr(eq + 1));
        if (!valid_key(key)) {
            ini.problems.push_back({line_no, "invalid key name"});
            continue;
        }
        if (section.empty()) {
            ini.problems.push_back({line_no, "directive outside of a section"});
            continue;
        }

        IniEntry entry;
        entry.line = line_no;
        entry.section.assign(section);
        entry.key.assign(key);
        entry.value.assign(value);
        ini.entries.push_back(std::move(entry));
    }
    return ini;
}

}  // namespace faro
