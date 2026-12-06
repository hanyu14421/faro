// Faro — shared diagnostics-producing value parsers for unit files.
// SPDX-License-Identifier: MIT
#include "faro/spawn.h"
#include "unit/unit_internal.hpp"

#include <string>

namespace faro {
namespace unit_detail {

int parse_sec_value(UnitFile &uf, const IniEntry &entry, int fallback)
{
    bool ok = false;
    int value = parse_sec(entry.value, fallback, &ok);

    if (!ok) {
        add_diag(uf, Severity::Error, "FARO.E.UNIT.DURATION", entry.line,
                 entry.key, "invalid duration: " + entry.value);
        return fallback;
    }
    return value;
}

std::vector<std::string> parse_command_value(UnitFile &uf, const IniEntry &entry)
{
    bool ok = true;
    std::vector<std::string> value = split_command(entry.value, &ok);

    if (!ok) {
        add_diag(uf, Severity::Error, "FARO.E.UNIT.COMMAND", entry.line, entry.key,
                 "unterminated quote or trailing backslash in command");
        return std::vector<std::string>();
    }
    return value;
}

void append_socket_listener(UnitFile &uf, const IniEntry &entry, ListenKind kind)
{
    if (uf.socket.listen.size() >= FARO_MAX_LISTEN_FDS) {
        add_diag(uf, Severity::Error, "FARO.E.SOCKET.MANY", entry.line, entry.key,
                 "too many listeners (max " + std::to_string(FARO_MAX_LISTEN_FDS) + ")");
        return;
    }
    uf.socket.listen.push_back({kind, entry.value});
}

}  // namespace unit_detail
}  // namespace faro
