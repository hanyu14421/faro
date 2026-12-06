// Faro — unit parser helpers and name/value utilities.
// SPDX-License-Identifier: MIT
#include "unit/unit.hpp"
#include "unit/unit_internal.hpp"

#include <cerrno>
#include <cmath>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <sstream>

#include <grp.h>
#include <linux/securebits.h>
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
std::vector<std::string> split_command(const std::string &value, bool *ok)
{
    std::vector<std::string> out;
    std::string cur;
    bool in_arg = false;
    bool valid = true;
    char quote = '\0';

    if (ok != nullptr) {
        *ok = false;
    }
    for (size_t i = 0; i < value.size(); i++) {
        char c = value[i];

        if (quote != '\0') {
            if (c == quote) {
                quote = '\0';
            } else if (c == '\\' && quote == '"') {
                if (i + 1 >= value.size()) {
                    valid = false;
                    break;
                }
                cur.push_back(value[++i]);
            } else {
                cur.push_back(c);
            }
            continue;
        }
        if (c == '\\') {
            if (i + 1 >= value.size()) {
                valid = false;
                break;
            }
            cur.push_back(value[++i]);
            in_arg = true;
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
    if (quote != '\0') {
        valid = false;
    }
    if (in_arg) {
        out.push_back(cur);
    }
    if (ok != nullptr) {
        *ok = valid;
    }
    return valid ? out : std::vector<std::string>();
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
        char *end = nullptr;
        errno = 0;
        unsigned long v = std::strtoul(text.c_str(), &end, 10);

        if (errno != 0 || end == text.c_str() || *end != '\0' || v > INT_MAX) {
            return false;
        }
        out = static_cast<int>(v);
        return true;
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

int parse_signed_int(const std::string &text, int fallback)
{
    char *end = nullptr;
    errno = 0;
    long v = std::strtol(text.c_str(), &end, 10);

    if (errno != 0 || end == text.c_str() || *end != '\0' || v < -1000000 || v > 1000000) {
        return fallback;
    }
    return static_cast<int>(v);
}

bool parse_octal(const std::string &text, int &out, int max_value)
{
    int v = 0;

    if (text.empty() || max_value < 0) {
        return false;
    }
    for (char c : text) {
        if (c < '0' || c > '7') {
            return false;
        }
        int digit = c - '0';

        if (v > (max_value - digit) / 8) {
            return false;
        }
        v = v * 8 + digit;
    }
    out = v;
    return true;
}

int parse_sec(const std::string &text, int fallback, bool *ok)
{
    // Accept "5", "5s", "1min".
    if (ok != nullptr) {
        *ok = false;
    }
    if (text.empty()) {
        return fallback;
    }
    int v = -1;

    if (text.back() == 's') {
        v = parse_int(text.substr(0, text.size() - 1), -1);
    } else if (text.size() > 3 && text.compare(text.size() - 3, 3, "min") == 0) {
        int minutes = parse_int(text.substr(0, text.size() - 3), -1);

        v = minutes < 0 ? -1 : minutes * 60;
    } else {
        v = parse_int(text, -1);
    }
    if (v < 0) {
        return fallback;
    }
    if (ok != nullptr) {
        *ok = true;
    }
    return v;
}

// "10", "10s", "500ms", "5min", "2h", "1d" -> seconds, -1 on error.
double parse_duration(const std::string &text, double fallback, bool *ok)
{
    if (ok != nullptr) {
        *ok = false;
    }
    if (text.empty()) {
        return fallback;
    }
    char *end = nullptr;
    errno = 0;
    double v = std::strtod(text.c_str(), &end);

    if (errno != 0 || end == text.c_str() || !std::isfinite(v) || v < 0.0) {
        return fallback;
    }
    std::string unit(end);
    double out = 0.0;

    if (unit.empty() || unit == "s") {
        out = v;
    } else if (unit == "ms") {
        out = v / 1000.0;
    } else if (unit == "min") {
        out = v * 60.0;
    } else if (unit == "h") {
        out = v * 3600.0;
    } else if (unit == "d") {
        out = v * 86400.0;
    } else {
        return fallback;
    }
    if (!std::isfinite(out) || out > 9000000000.0) {
        return fallback;
    }
    if (ok != nullptr) {
        *ok = true;
    }
    return out;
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

namespace {

struct CapName {
    const char *name;
    unsigned int bit;
};

/* Linux capability numbers are stable ABI.  Keep the list local so faro does
 * not need libcap or a runtime dependency for the dinit capabilities key. */
const CapName k_cap_names[] = {
    {"chown", 0}, {"dac_override", 1}, {"dac_read_search", 2},
    {"fowner", 3}, {"fsetid", 4}, {"kill", 5}, {"setgid", 6},
    {"setuid", 7}, {"setpcap", 8}, {"linux_immutable", 9},
    {"net_bind_service", 10}, {"net_broadcast", 11}, {"net_admin", 12},
    {"net_raw", 13}, {"ipc_lock", 14}, {"ipc_owner", 15},
    {"sys_module", 16}, {"sys_rawio", 17}, {"sys_chroot", 18},
    {"sys_ptrace", 19}, {"sys_pacct", 20}, {"sys_admin", 21},
    {"sys_boot", 22}, {"sys_nice", 23}, {"sys_resource", 24},
    {"sys_time", 25}, {"sys_tty_config", 26}, {"mknod", 27},
    {"lease", 28}, {"audit_write", 29}, {"audit_control", 30},
    {"setfcap", 31}, {"mac_override", 32}, {"mac_admin", 33},
    {"syslog", 34}, {"wake_alarm", 35}, {"block_suspend", 36},
    {"audit_read", 37}, {"perfmon", 38}, {"bpf", 39},
    {"checkpoint_restore", 40},
};

bool cap_number(const std::string &raw, unsigned int &out)
{
    std::string name = lower_copy(trim_copy(raw));

    if (name.compare(0, 4, "cap_") == 0) {
        name = name.substr(4);
    }
    for (const auto &entry : k_cap_names) {
        if (name == entry.name) {
            out = entry.bit;
            return true;
        }
    }
    return false;
}

}  // namespace

namespace unit_detail {

bool parse_capability_iab(const std::string &text, CapabilityIab &out,
                          std::string &err)
{
    out = CapabilityIab{};
    std::string value = trim_copy(text);

    if (value.empty()) {
        err = "capabilities requires an IAB capability list";
        return false;
    }
    size_t start = 0;

    while (start <= value.size()) {
        size_t comma = value.find(',', start);
        std::string token = trim_copy(value.substr(
            start, comma == std::string::npos ? std::string::npos : comma - start));
        bool inh = false;
        bool amb = false;
        bool blocked = false;
        size_t i = 0;

        while (i < token.size()) {
            if (token[i] == '%') {
                inh = true;
            } else if (token[i] == '^') {
                inh = true;
                amb = true;
            } else if (token[i] == '!') {
                blocked = true;
            } else {
                break;
            }
            i++;
        }
        std::string cap_text = trim_copy(token.substr(i));
        unsigned int bit = 0;

        if (cap_text.empty() || !cap_number(cap_text, bit)) {
            err = "unknown capability: " + (cap_text.empty() ? token : cap_text);
            return false;
        }
        if (inh) {
            out.inheritable |= 1ull << bit;
        }
        if (amb) {
            out.ambient |= 1ull << bit;
        }
        if (blocked) {
            out.blocked |= 1ull << bit;
        }
        if (comma == std::string::npos) {
            break;
        }
        start = comma + 1;
    }
    return true;
}

bool parse_securebits(const std::string &text, unsigned long &out,
                      std::string &err)
{
    out = 0;
    for (const auto &flag : split_ws(text)) {
        if (flag == "noroot") {
            out |= SECBIT_NOROOT;
        } else if (flag == "noroot-locked") {
            out |= SECBIT_NOROOT_LOCKED;
        } else if (flag == "no-setuid-fixup") {
            out |= SECBIT_NO_SETUID_FIXUP;
        } else if (flag == "no-setuid-fixup-locked") {
            out |= SECBIT_NO_SETUID_FIXUP_LOCKED;
        } else if (flag == "keep-caps") {
            out |= SECBIT_KEEP_CAPS;
        } else if (flag == "keep-caps-locked") {
            out |= SECBIT_KEEP_CAPS_LOCKED;
        } else {
            err = "unknown securebits flag: " + flag;
            return false;
        }
    }
    return true;
}

}  // namespace unit_detail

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
