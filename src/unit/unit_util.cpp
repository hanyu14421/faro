// Faro — unit parser helpers and name/value utilities.
// SPDX-License-Identifier: MIT
#include "unit/unit.hpp"
#include "unit/unit_internal.hpp"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <sstream>

#include <grp.h>
#include <pwd.h>

namespace faro {

namespace unit_detail {


void add_diag(UnitFile &uf, Severity sev, const char *code, int line,
              const std::string &key, const std::string &message)
{
    Diag d;

    d.sev = sev;
    d.code = code;
    d.file = uf.path;
    d.line = line;
    d.key = key;
    d.message = message;
    uf.diags.push_back(std::move(d));
}

std::vector<std::string> split_list(const std::string &value)
{
    std::istringstream in(value);
    std::vector<std::string> out;
    std::string item;

    while (in >> item) {
        out.push_back(item);
    }
    return out;
}

// Splits a command line honouring double/single quotes and backslash escapes.
std::vector<std::string> split_command(const std::string &value)
{
    std::vector<std::string> out;
    std::string cur;
    bool in_arg = false;
    char quote = '\0';

    for (size_t i = 0; i < value.size(); i++) {
        char c = value[i];

        if (quote != '\0') {
            if (c == quote) {
                quote = '\0';
            } else if (c == '\\' && quote == '"' && i + 1 < value.size()) {
                cur.push_back(value[++i]);
            } else {
                cur.push_back(c);
            }
            continue;
        }
        if (c == '"' || c == '\'') {
            quote = c;
            in_arg = true;
            continue;
        }
        if (c == ' ' || c == '\t') {
            if (in_arg) {
                out.push_back(cur);
                cur.clear();
                in_arg = false;
            }
            continue;
        }
        cur.push_back(c);
        in_arg = true;
    }
    if (in_arg) {
        out.push_back(cur);
    }
    return out;
}

bool is_sandbox_key(const std::string &key)
{
    static const char *const k_sandbox[] = {
        "ProtectSystem", "ProtectHome", "PrivateTmp", "PrivateDevices",
        "PrivateNetwork", "ProtectKernelTunables", "ProtectKernelModules",
        "ProtectControlGroups", "NoNewPrivileges", "CapabilityBoundingSet",
        "AmbientCapabilities", "RestrictAddressFamilies", "SystemCallFilter",
        "SystemCallArchitectures", "ReadWritePaths", "ReadOnlyPaths",
        "InaccessiblePaths", "MemoryMax", "MemoryHigh", "CPUQuota", "CPUWeight",
        "TasksMax", "IOWeight", "DeviceAllow", "NamespaceSandbox",
    };

    for (const char *k : k_sandbox) {
        if (key == k) {
            return true;
        }
        size_t n = std::strlen(k);

        if (key.size() == n) {
            bool same = true;

            for (size_t i = 0; i < n; i++) {
                char c = key[i];

                if (c >= 'A' && c <= 'Z') {
                    c = static_cast<char>(c - 'A' + 'a');
                }
                char d = k[i];

                if (d >= 'A' && d <= 'Z') {
                    d = static_cast<char>(d - 'A' + 'a');
                }
                if (c != d) {
                    same = false;
                    break;
                }
            }
            if (same) {
                return true;
            }
        }
    }
    return false;
}

std::vector<std::string> split_ws(const std::string &text)
{
    std::vector<std::string> out;
    size_t i = 0;

    while (i < text.size()) {
        while (i < text.size() && (text[i] == ' ' || text[i] == '\t')) {
            i++;
        }
        size_t start = i;

        while (i < text.size() && text[i] != ' ' && text[i] != '\t') {
            i++;
        }
        if (i > start) {
            out.push_back(text.substr(start, i - start));
        }
    }
    return out;
}

// Numeric id or a name resolved through /etc/passwd or /etc/group.
bool parse_id(const std::string &text, bool group, int &out)
{
    if (text.empty()) {
        return false;
    }
    bool digits = true;
    for (char c : text) {
        if (c < '0' || c > '9') {
            digits = false;
            break;
        }
    }
    if (digits) {
        out = std::atoi(text.c_str());
        return out >= 0;
    }
    if (group) {
        struct group *g = getgrnam(text.c_str());

        if (g == nullptr) {
            return false;
        }
        out = static_cast<int>(g->gr_gid);
        return true;
    }
    struct passwd *p = getpwnam(text.c_str());

    if (p == nullptr) {
        return false;
    }
    out = static_cast<int>(p->pw_uid);
    return true;
}

int parse_int(const std::string &text, int fallback)
{
    char *end = nullptr;
    errno = 0;
    long v = std::strtol(text.c_str(), &end, 10);

    if (errno != 0 || end == text.c_str() || *end != '\0' || v < 0 || v > 1000000) {
        return fallback;
    }
    return static_cast<int>(v);
}

int parse_sec(const std::string &text, int fallback)
{
    // Accept "5", "5s", "1min".
    if (text.empty()) {
        return fallback;
    }
    if (text.back() == 's') {
        return parse_int(text.substr(0, text.size() - 1), fallback);
    }
    if (text.size() > 3 && text.compare(text.size() - 3, 3, "min") == 0) {
        int v = parse_int(text.substr(0, text.size() - 3), -1);
        return (v < 0) ? fallback : v * 60;
    }
    return parse_int(text, fallback);
}

// "10", "10s", "500ms", "5min", "2h", "1d" -> seconds, -1 on error.
double parse_duration(const std::string &text, double fallback)
{
    if (text.empty()) {
        return fallback;
    }
    char *end = nullptr;
    errno = 0;
    double v = std::strtod(text.c_str(), &end);

    if (errno != 0 || end == text.c_str() || v < 0) {
        return fallback;
    }
    std::string unit(end);
    if (unit.empty() || unit == "s") {
        return v;
    }
    if (unit == "ms") {
        return v / 1000.0;
    }
    if (unit == "min") {
        return v * 60.0;
    }
    if (unit == "h") {
        return v * 3600.0;
    }
    if (unit == "d") {
        return v * 86400.0;
    }
    return fallback;
}

bool ends_with(const std::string &s, const char *suffix)
{
    size_t n = std::strlen(suffix);

    return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

}  // namespace unit_detail


bool path_has_dot_component(const std::string &path)
{
    size_t start = 0;

    while (start <= path.size()) {
        size_t slash = path.find('/', start);
        std::string part = path.substr(start, slash == std::string::npos
                                                  ? std::string::npos
                                                  : slash - start);

        if (part == "." || part == "..") {
            return true;
        }
        if (slash == std::string::npos) {
            break;
        }
        start = slash + 1;
    }
    return false;
}

const char *kind_name(UnitKind kind)
{
    switch (kind) {
    case UnitKind::Timer:
        return "timer";
    case UnitKind::Socket:
        return "socket";
    case UnitKind::Target:
        return "target";
    case UnitKind::Mount:
        return "mount";
    case UnitKind::Swap:
        return "swap";
    case UnitKind::Service:
        break;
    }
    return "service";
}

const char *kind_suffix(UnitKind kind)
{
    switch (kind) {
    case UnitKind::Timer:
        return ".timer";
    case UnitKind::Socket:
        return ".socket";
    case UnitKind::Target:
        return ".target";
    case UnitKind::Mount:
        return ".mount";
    case UnitKind::Swap:
        return ".swap";
    case UnitKind::Service:
        break;
    }
    return ".service";
}

bool UnitFile::ok() const
{
    for (const auto &d : diags) {
        if (d.sev == Severity::Error) {
            return false;
        }
    }
    return true;
}

const char *severity_name(Severity sev)
{
    switch (sev) {
    case Severity::Error:
        return "ERROR";
    case Severity::Warning:
        return "WARNING";
    case Severity::Info:
        return "INFO";
    }
    return "INFO";
}

const char *type_name(SvcType type)
{
    switch (type) {
    case SvcType::Process:
        return "process";
    case SvcType::Scripted:
        return "scripted";
    case SvcType::Notify:
        return "notify";
    case SvcType::BgProcess:
        return "bgprocess";
    case SvcType::Triggered:
        return "triggered";
    }
    return "process";
}

std::string base_name(const std::string &path)
{
    size_t slash = path.find_last_of('/');

    return (slash == std::string::npos) ? path : path.substr(slash + 1);
}

std::string strip_unit_suffix(const std::string &name)
{
    static const char *const k_suffixes[] = {".service", ".socket", ".timer", ".target", ".mount", ".swap"};

    for (const char *suffix : k_suffixes) {
        size_t n = std::strlen(suffix);

        if (name.size() > n && name.compare(name.size() - n, n, suffix) == 0) {
            return name.substr(0, name.size() - n);
        }
    }
    return name;
}

std::string trim_copy(const std::string &s)
{
    size_t a = 0;
    size_t b = s.size();

    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r')) {
        a++;
    }
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r')) {
        b--;
    }
    return s.substr(a, b - a);
}

std::string lower_copy(const std::string &s)
{
    std::string out = s;

    for (char &c : out) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return out;
}

std::string scalar_value(const std::string &raw)
{
    std::string v = trim_copy(raw);

    if (v.size() >= 2 && ((v.front() == '"' && v.back() == '"') ||
                          (v.front() == '\'' && v.back() == '\''))) {
        char q = v.front();
        std::string out;

        for (size_t i = 1; i + 1 < v.size(); i++) {
            if (v[i] == '\\' && i + 1 < v.size() - 1) {
                out.push_back(v[++i]);
            } else {
                out.push_back(v[i]);
            }
        }
        (void)q;
        return out;
    }
    return v;
}

bool bool_value(const std::string &raw)
{
    std::string v = lower_copy(scalar_value(raw));

    return v == "yes" || v == "true" || v == "1" || v == "on";
}


namespace unit_detail {

std::string trim_copy(const std::string &s) { return faro::trim_copy(s); }
std::string lower_copy(const std::string &s) { return faro::lower_copy(s); }
std::string scalar_value(const std::string &raw) { return faro::scalar_value(raw); }
bool bool_value(const std::string &raw) { return faro::bool_value(raw); }

}  // namespace unit_detail

}  // namespace faro
