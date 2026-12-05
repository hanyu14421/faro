// Faro — unit model and parser.
// SPDX-License-Identifier: MIT
#include "unit/unit.hpp"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>

#include "unit/ini.hpp"

#include <grp.h>
#include <pwd.h>
#include <cstdlib>

namespace faro {

/* Lexical path simplification cannot be used for paths that cross symlinks:
 * "/a/link/../mnt" is not necessarily "/a/mnt" to the kernel.  Unit mount
 * points therefore reject "." and ".." components instead of guessing. */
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

namespace {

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

}  // namespace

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

struct RawEntry {
    int line = 0;
    std::string key;
    std::string value;
    bool append = false;
};

std::vector<RawEntry> parse_dinit_lines(const std::string &text,
                                        std::vector<IniProblem> &problems)
{
    std::vector<RawEntry> out;
    std::size_t start = 0;
    int line_no = 0;

    while (start <= text.size()) {
        std::size_t end = text.find('\n', start);
        std::string line = text.substr(start, end == std::string::npos ? std::string::npos
                                                                      : end - start);

        line_no++;
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        line = trim_copy(line);
        if (line.empty() || line[0] == '#') {
            if (end == std::string::npos) {
                break;
            }
            start = end + 1;
            continue;
        }

        bool quote = false;
        char qch = '\0';
        bool escaped = false;
        std::size_t sep = std::string::npos;

        for (std::size_t i = 0; i < line.size(); i++) {
            char c = line[i];

            if (escaped) {
                escaped = false;
                continue;
            }
            if (c == '\\') {
                escaped = true;
                continue;
            }
            if (quote) {
                if (c == qch) {
                    quote = false;
                }
                continue;
            }
            if (c == '"' || c == '\'') {
                quote = true;
                qch = c;
                continue;
            }
            if (c == '#') {
                if (i == 0 || line[i - 1] == ' ' || line[i - 1] == '\t') {
                    line.resize(i);
                    break;
                }
            }
            if (c == '=' || c == ':') {
                sep = i;
                break;
            }
        }

        if (sep == std::string::npos) {
            problems.push_back({line_no, "expected key = value"});
            if (end == std::string::npos) {
                break;
            }
            start = end + 1;
            continue;
        }

        RawEntry e;
        e.line = line_no;
        std::size_t key_end = sep;
        if (key_end > 0 && line[key_end - 1] == '+') {
            e.append = true;
            key_end--;
        }
        e.key = lower_copy(trim_copy(line.substr(0, key_end)));
        e.value = trim_copy(line.substr(sep + 1));
        if (e.key.empty()) {
            problems.push_back({line_no, "empty key"});
        } else {
            out.push_back(std::move(e));
        }
        if (end == std::string::npos) {
            break;
        }
        start = end + 1;
    }
    return out;
}

UnitFile parse_unit_file(const std::string &path)
{
    UnitFile uf;
    std::ifstream in(path);
    std::stringstream buffer;

    uf.path = path;
    uf.name = strip_unit_suffix(base_name(path));
    if (ends_with(base_name(path), ".timer")) {
        uf.kind = UnitKind::Timer;
    } else if (ends_with(base_name(path), ".socket")) {
        uf.kind = UnitKind::Socket;
    } else if (ends_with(base_name(path), ".target")) {
        uf.kind = UnitKind::Target;
    } else if (ends_with(base_name(path), ".mount")) {
        uf.kind = UnitKind::Mount;
    } else if (ends_with(base_name(path), ".swap")) {
        uf.kind = UnitKind::Swap;
    }

    if (!in) {
        add_diag(uf, Severity::Error, "FARO.E.UNIT.OPEN", 0, "", "cannot open unit file");
        return uf;
    }
    buffer << in.rdbuf();

    std::vector<IniProblem> problems;
    std::vector<RawEntry> raw = parse_dinit_lines(buffer.str(), problems);
    for (const auto &p : problems) {
        add_diag(uf, Severity::Error, "FARO.E.UNIT.SYNTAX", p.line, "", p.message);
    }

    Ini ini;
    auto add = [&](int line, const std::string &section, const std::string &key,
                   const std::string &value) {
        IniEntry e;
        e.line = line;
        e.section = section;
        e.key = key;
        e.value = value;
        ini.entries.push_back(std::move(e));
    };
    auto append_or_add = [&](int line, const std::string &section, const std::string &key,
                             const std::string &value, bool append) {
        if (append) {
            for (auto it = ini.entries.rbegin(); it != ini.entries.rend(); ++it) {
                if (it->section == section && it->key == key) {
                    it->value += " " + value;
                    return;
                }
            }
        }
        add(line, section, key, value);
    };

    bool explicit_type = false;
    for (const auto &e : raw) {
        const std::string key = e.key;
        const std::string val = e.value;

        if (key == "type") {
            std::string t = lower_copy(scalar_value(val));
            explicit_type = true;
            if (t == "process") {
                uf.kind = UnitKind::Service;
                uf.spec.type = SvcType::Process;
                add(e.line, "Service", "Type", "process");
            } else if (t == "scripted") {
                uf.kind = UnitKind::Service;
                uf.spec.type = SvcType::Scripted;
                add(e.line, "Service", "Type", "scripted");
            } else if (t == "notify") {
                uf.kind = UnitKind::Service;
                uf.spec.type = SvcType::Notify;
                add(e.line, "Service", "Type", "notify");
            } else if (t == "bgprocess") {
                uf.kind = UnitKind::Service;
                uf.spec.type = SvcType::BgProcess;
            } else if (t == "triggered") {
                uf.kind = UnitKind::Target;
                uf.spec.type = SvcType::Triggered;
            } else if (t == "internal") {
                uf.kind = UnitKind::Target;
            } else if (t == "timer") {
                uf.kind = UnitKind::Timer;
            } else if (t == "socket") {
                uf.kind = UnitKind::Socket;
            } else if (t == "mount") {
                uf.kind = UnitKind::Mount;
            } else if (t == "swap") {
                uf.kind = UnitKind::Swap;
            } else {
                add_diag(uf, Severity::Error, "FARO.E.UNIT.TYPE", e.line, key,
                         "unsupported service type: " + t);
            }
            continue;
        }
        if (uf.kind == UnitKind::Mount) {
            if (key == "what") {
                uf.mount.what = scalar_value(val);
                continue;
            } else if (key == "where") {
                uf.mount.where = scalar_value(val);
                continue;
            } else if (key == "fstype" || key == "fs-type") {
                uf.mount.fstype = scalar_value(val);
                continue;
            } else if (key == "options" || key == "faro-mount-options") {
                uf.mount.options = scalar_value(val);
                continue;
            } else if (key == "faro-mount-lazy") {
                uf.mount.lazy = bool_value(val);
                continue;
            } else if (key == "faro-mount-timeout") {
                uf.mount.timeout_sec = parse_int(val, 0);
                continue;
            } else if (key == "faro-mount-device-wait") {
                uf.mount.device_wait_sec = parse_int(val, 5);
                if (uf.mount.device_wait_sec < 0) {
                    uf.mount.device_wait_sec = 0;
                }
                continue;
            } else if (key == "faro-mount-critical") {
                uf.mount.critical = bool_value(val);
                continue;
            } else if (key == "faro-mount-auto") {
                uf.mount.auto_start = bool_value(val);
                continue;
            } else if (key == "faro-mount-noauto") {
                uf.mount.auto_start = !bool_value(val);
                continue;
            } else if (key == "faro-description") {
                uf.spec.description = scalar_value(val);
                continue;
            } else if (key == "faro-group") {
                add_diag(uf, Severity::Warning, "FARO.W.UNIT.UNKNOWN", e.line, key,
                         "group is not meaningful for a mount unit");
                continue;
            } else if (key.compare(0, 5, "faro-") == 0) {
                add_diag(uf, Severity::Error, "FARO.E.UNIT.EXT", e.line, key,
                         "unknown faro extension key");
                continue;
            }
            /* Common dinit keys (depends-on, after, restart, ...) fall
             * through to the normal handlers below. */
        }
        if (uf.kind == UnitKind::Swap) {
            if (key == "what") {
                uf.swap.what = scalar_value(val);
                continue;
            } else if (key == "options") {
                uf.swap.options = scalar_value(val);
                continue;
            } else if (key == "faro-swap-auto") {
                uf.swap.auto_start = bool_value(val);
                continue;
            } else if (key == "faro-swap-noauto") {
                uf.swap.auto_start = !bool_value(val);
                continue;
            } else if (key == "faro-description") {
                uf.spec.description = scalar_value(val);
                continue;
            } else if (key.compare(0, 5, "faro-") == 0) {
                add_diag(uf, Severity::Error, "FARO.E.UNIT.EXT", e.line, key,
                         "unknown faro extension key");
                continue;
            }
        }
        if (key == "command") {
            append_or_add(e.line, "Service", "ExecStart", val, e.append);
        } else if (key == "stop-command") {
            append_or_add(e.line, "Service", "stop-command", val, e.append);
        } else if (key == "working-dir") {
            add(e.line, "Service", "WorkingDirectory", scalar_value(val));
        } else if (key == "run-as") {
            add(e.line, "Service", "User", scalar_value(val));
        } else if (key == "env-file") {
            add(e.line, "Service", "EnvironmentFile", scalar_value(val));
        } else if (key == "restart") {
            std::string v = lower_copy(scalar_value(val));
            if (v == "yes" || v == "true") {
                v = "always";
            } else if (v == "no" || v == "false") {
                v = "no";
            }
            add(e.line, "Service", "Restart", v);
        } else if (key == "restart-delay") {
            add(e.line, "Service", "restart-delay", val);
        } else if (key == "restart-limit-count") {
            add(e.line, "Service", "restart-limit-count", val);
        } else if (key == "restart-limit-interval") {
            add(e.line, "Service", "StartLimitIntervalSec", val);
        } else if (key == "start-timeout") {
            add(e.line, "Service", "TimeoutStartSec", val);
        } else if (key == "stop-timeout") {
            add(e.line, "Service", "TimeoutStopSec", val);
        } else if (key == "term-signal") {
            add(e.line, "Service", "term-signal", scalar_value(val));
        } else if (key == "nice") {
            add(e.line, "Service", "Nice", val);
        } else if (key == "run-in-cgroup") {
            add(e.line, "Service", "run-in-cgroup", scalar_value(val));
        } else if (key == "smooth-recovery") {
            add(e.line, "Service", "smooth-recovery", val);
        } else if (key == "depends-on") {
            add(e.line, "Unit", "Requires", val);
        } else if (key == "waits-for") {
            add(e.line, "Unit", "Wants", val);
        } else if (key == "depends-ms") {
            add(e.line, "Unit", "Milestones", val);
        } else if (key == "after") {
            add(e.line, "Unit", "After", val);
        } else if (key == "before") {
            add(e.line, "Unit", "Before", val);
        } else if (key == "pid-file") {
            add(e.line, "Service", "PIDFile", scalar_value(val));
        } else if (key == "chain-to") {
            add(e.line, "Service", "ChainTo", scalar_value(val));
        } else if (key == "always-chain") {
            add(e.line, "Service", "AlwaysChain", val);
        } else if (key == "options") {
            add_diag(uf, Severity::Info, "FARO.I.UNIT.OPTIONS", e.line, key,
                     "options= is accepted as a hint and has no effect");
        } else if (key.compare(0, 6, "rlimit") == 0) {
            add_diag(uf, Severity::Warning, "FARO.W.UNIT.RLIMIT", e.line, key,
                     "rlimit keys are recognised but not applied yet");
        } else if (key == "log-type" || key == "log-file") {
            add_diag(uf, Severity::Warning, "FARO.W.UNIT.LOG", e.line, key,
                     "faro always writes plain text to <log-dir>/<unit>.log");
        } else if (key == "faro-description") {
            add(e.line, "Unit", "Description", scalar_value(val));
        } else if (key == "faro-group") {
            add(e.line, "Service", "Group", scalar_value(val));
        } else if (key == "faro-environment") {
            add(e.line, "Service", "Environment", scalar_value(val));
        } else if (key == "faro-requires-mounts-for") {
            add(e.line, "Service", "RequiresMountsFor", val);
        } else if (key == "faro-exec-start-pre") {
            append_or_add(e.line, "Service", "ExecStartPre", val, e.append);
        } else if (key == "faro-exec-start-post") {
            append_or_add(e.line, "Service", "ExecStartPost", val, e.append);
        } else if (key == "faro-exec-reload") {
            append_or_add(e.line, "Service", "ExecReload", val, e.append);
        } else if (key == "faro-exec-stop-post") {
            append_or_add(e.line, "Service", "ExecStopPost", val, e.append);
        } else if (key == "faro-notify") {
            if (bool_value(val)) {
                add(e.line, "Service", "Type", "notify");
                uf.spec.type = SvcType::Notify;
            }
        } else if (key == "faro-notify-access") {
            add(e.line, "Service", "NotifyAccess", scalar_value(val));
        } else if (key == "faro-watchdog-sec") {
            add(e.line, "Service", "WatchdogSec", val);
        } else if (key == "faro-remain-after-exit") {
            add(e.line, "Service", "RemainAfterExit", val);
        } else if (key == "faro-before-local-fs") {
            add(e.line, "Service", "BeforeLocalFS", val);
        } else if (key == "faro-success-exit-status") {
            add(e.line, "Service", "SuccessExitStatus", val);
        } else if (key == "faro-restart-prevent-exit-status") {
            add(e.line, "Service", "RestartPreventExitStatus", val);
        } else if (key == "faro-restart-force-exit-status") {
            add(e.line, "Service", "RestartForceExitStatus", val);
        } else if (key == "faro-kill-signal") {
            add(e.line, "Service", "KillSignal", scalar_value(val));
        } else if (key == "faro-final-kill-signal") {
            add(e.line, "Service", "FinalKillSignal", scalar_value(val));
        } else if (key == "faro-failure-conditions") {
            add(e.line, "Service", "failure-conditions", scalar_value(val));
        } else if (key == "faro-kill-mode") {
            add(e.line, "Service", "KillMode", scalar_value(val));
        } else if (key == "faro-send-sigkill") {
            add(e.line, "Service", "SendSIGKILL", val);
        } else if (key == "faro-umask") {
            add(e.line, "Service", "UMask", scalar_value(val));
        } else if (key == "faro-start-limit-burst") {
            add(e.line, "Service", "StartLimitBurst", val);
        } else if (key == "faro-unit") {
            add(e.line, "Timer", "Unit", scalar_value(val));
        } else if (key == "faro-on-boot" || key == "faro-on-startup" ||
                   key == "faro-on-active" || key == "faro-on-unit-active" ||
                   key == "faro-on-unit-inactive") {
            std::string mapped = key == "faro-on-boot" ? "OnBootSec" :
                                 key == "faro-on-startup" ? "OnStartupSec" :
                                 key == "faro-on-active" ? "OnActiveSec" :
                                 key == "faro-on-unit-active" ? "OnUnitActiveSec" :
                                                               "OnUnitInactiveSec";
            add(e.line, "Timer", mapped, val);
        } else if (key == "faro-on-calendar") {
            add(e.line, "Timer", "OnCalendar", val);
        } else if (key == "faro-accuracy-sec") {
            add(e.line, "Timer", "AccuracySec", val);
        } else if (key == "faro-randomized-delay-sec") {
            add(e.line, "Timer", "RandomizedDelaySec", val);
        } else if (key == "faro-remain-after-elapse") {
            add(e.line, "Timer", "RemainAfterElapse", val);
        } else if (key == "faro-persistent") {
            add(e.line, "Timer", "Persistent", val);
        } else if (key == "faro-service") {
            add(e.line, "Socket", "Service", scalar_value(val));
        } else if (key == "faro-listen-stream") {
            add(e.line, "Socket", "ListenStream", scalar_value(val));
        } else if (key == "faro-listen-datagram") {
            add(e.line, "Socket", "ListenDatagram", scalar_value(val));
        } else if (key == "faro-listen-fifo") {
            add(e.line, "Socket", "ListenFIFO", scalar_value(val));
        } else if (key == "faro-listen-netlink") {
            add(e.line, "Socket", "ListenNetlink", scalar_value(val));
        } else if (key == "faro-listen-sequential-packet") {
            add(e.line, "Socket", "ListenSequentialPacket", scalar_value(val));
        } else if (key == "faro-accept") {
            add(e.line, "Socket", "Accept", val);
        } else if (key == "faro-socket-mode") {
            add(e.line, "Socket", "SocketMode", scalar_value(val));
        } else if (key == "faro-listen-backlog") {
            add(e.line, "Socket", "ListenBacklog", val);
        } else if (key == "faro-socket-user") {
            add(e.line, "Socket", "SocketUser", scalar_value(val));
        } else if (key == "faro-socket-group") {
            add(e.line, "Socket", "SocketGroup", scalar_value(val));
        } else if (key == "faro-reuse-port") {
            add(e.line, "Socket", "ReusePort", val);
        } else if (key == "faro-free-bind") {
            add(e.line, "Socket", "FreeBind", val);
        } else if (key == "faro-pass-credentials") {
            add(e.line, "Socket", "PassCredentials", val);
        } else if (key == "faro-bind-ipv6-only") {
            add(e.line, "Socket", "BindIPv6Only", scalar_value(val));
        } else if (key == "faro-file-descriptor-name") {
            add(e.line, "Socket", "FileDescriptorName", scalar_value(val));
        } else if (key == "faro-symlinks") {
            add(e.line, "Socket", "Symlinks", val);
        } else if (key.compare(0, 5, "faro-") == 0) {
            add_diag(uf, Severity::Error, "FARO.E.UNIT.EXT", e.line, key,
                     "unknown faro extension key");
        } else if (is_sandbox_key(key)) {
            add(e.line, "Service", key, val);
        } else {
            add(e.line, uf.kind == UnitKind::Timer ? "Timer" :
                          uf.kind == UnitKind::Socket ? "Socket" :
                          uf.kind == UnitKind::Target ? "Unit" : "Service",
                key, val);
        }
    }

    if (!explicit_type && uf.kind == UnitKind::Service && uf.spec.type == SvcType::Notify) {
        add(0, "Service", "Type", "notify");
    }

    for (const auto &p : ini.problems) {
        add_diag(uf, Severity::Error, "FARO.E.UNIT.SYNTAX", p.line, "", p.message);
    }

    for (const auto &e : ini.entries) {
        const std::string &sec = e.section;
        const std::string &key = e.key;

        if (is_sandbox_key(key)) {
            add_diag(uf, Severity::Error, "FARO.E.SANDBOX.UNSUPPORTED", e.line, key,
                     "sandboxing is never supported; use a container or VM instead");
            continue;
        }

        if (sec == "Unit") {
            if (key == "Description") {
                uf.spec.description = e.value;
            } else if (key == "Requires") {
                for (const auto &n : split_list(e.value)) {
                    uf.spec.requires_names.push_back(strip_unit_suffix(n));
                }
            } else if (key == "Wants") {
                for (const auto &n : split_list(e.value)) {
                    uf.spec.wants_names.push_back(strip_unit_suffix(n));
                }
            } else if (key == "Milestones") {
                for (const auto &n : split_list(e.value)) {
                    uf.spec.milestones_names.push_back(strip_unit_suffix(n));
                }
            } else if (key == "After") {
                for (const auto &n : split_list(e.value)) {
                    uf.spec.after_names.push_back(strip_unit_suffix(n));
                }
            } else if (key == "Before") {
                for (const auto &n : split_list(e.value)) {
                    uf.spec.before_names.push_back(strip_unit_suffix(n));
                }
            } else {
                add_diag(uf, Severity::Warning, "FARO.W.UNIT.UNKNOWN", e.line, key,
                         "unknown or unimplemented [Unit] directive");
            }
            continue;
        }

        if (sec == "Service") {
            if (key == "Type") {
                if (e.value == "process") {
                    uf.spec.type = SvcType::Process;
                } else if (e.value == "scripted" || e.value == "oneshot") {
                    uf.spec.type = SvcType::Scripted;
                } else if (e.value == "notify") {
                    uf.spec.type = SvcType::Notify;
                } else if (e.value == "bgprocess") {
                    uf.spec.type = SvcType::BgProcess;
                } else if (e.value == "triggered") {
                    uf.spec.type = SvcType::Triggered;
                } else {
                    add_diag(uf, Severity::Error, "FARO.E.UNIT.TYPE", e.line, key,
                             "unsupported service type: " + e.value);
                }
            } else if (key == "ExecStart") {
                uf.spec.exec_start = split_command(e.value);
            } else if (key == "ExecStartPre") {
                uf.spec.exec_start_pre = split_command(e.value);
            } else if (key == "ExecStartPost") {
                uf.spec.exec_start_post = split_command(e.value);
            } else if (key == "ExecStopPost") {
                uf.spec.exec_stop_post = split_command(e.value);
            } else if (key == "ExecReload") {
                uf.spec.exec_reload = split_command(e.value);
            } else if (key == "WorkingDirectory") {
                uf.spec.working_dir = e.value;
            } else if (key == "User") {
                uf.spec.user = e.value;
            } else if (key == "Group") {
                uf.spec.group = e.value;
            } else if (key == "RequiresMountsFor") {
                for (const auto &p : split_list(e.value)) {
                    uf.spec.requires_mounts_for.push_back(p);
                }
            } else if (key == "EnvironmentFile") {
                uf.spec.env_files.push_back(e.value);
            } else if (key == "Environment") {
                size_t eq = e.value.find('=');
                if (eq == std::string::npos) {
                    add_diag(uf, Severity::Error, "FARO.E.UNIT.ENV", e.line, key,
                             "Environment= expects NAME=value");
                } else {
                    uf.spec.env.emplace_back(e.value.substr(0, eq), e.value.substr(eq + 1));
                }
            } else if (key == "Restart") {
                if (e.value == "no") {
                    uf.spec.restart = RestartPolicy::No;
                } else if (e.value == "on-failure") {
                    uf.spec.restart = RestartPolicy::OnFailure;
                } else if (e.value == "always" || e.value == "yes") {
                    uf.spec.restart = RestartPolicy::Always;
                } else if (e.value == "on-success") {
                    uf.spec.restart = RestartPolicy::OnSuccess;
                } else if (e.value == "on-abnormal") {
                    uf.spec.restart = RestartPolicy::OnAbnormal;
                } else if (e.value == "on-abort") {
                    uf.spec.restart = RestartPolicy::OnAbort;
                } else {
                    add_diag(uf, Severity::Error, "FARO.E.UNIT.RESTART", e.line, key,
                             "unsupported Restart value: " + e.value);
                }
            } else if (key == "RestartSec") {
                uf.spec.restart_sec = parse_sec(e.value, uf.spec.restart_sec);
            } else if (key == "StartLimitIntervalSec") {
                uf.spec.start_limit_interval_sec = parse_duration(e.value, 1.0);
            } else if (key == "StartLimitBurst") {
                char *end = nullptr;
                long n = std::strtol(e.value.c_str(), &end, 10);

                if (end == e.value.c_str() || *end != '\0' || n < 0) {
                    add_diag(uf, Severity::Error, "FARO.E.UNIT.RESTART", e.line, key,
                             "StartLimitBurst= expects a non-negative integer");
                } else {
                    uf.spec.start_limit_burst = static_cast<int>(n);
                }
            } else if (key == "SuccessExitStatus") {
                for (const auto &n : split_list(e.value)) {
                    uf.spec.success_exit_status.push_back(n);
                }
            } else if (key == "RestartPreventExitStatus") {
                for (const auto &n : split_list(e.value)) {
                    uf.spec.restart_prevent_exit_status.push_back(n);
                }
            } else if (key == "RestartForceExitStatus") {
                for (const auto &n : split_list(e.value)) {
                    uf.spec.restart_force_exit_status.push_back(n);
                }
            } else if (key == "smooth-recovery") {
                uf.spec.smooth_recovery = (e.value == "yes" || e.value == "true");
            } else if (key == "RemainAfterExit") {
                uf.spec.remain_after_exit = (e.value == "yes" || e.value == "true");
            } else if (key == "BeforeLocalFS") {
                uf.spec.before_local_fs = (e.value == "yes" || e.value == "true");
            } else if (key == "NotifyAccess") {
                if (e.value == "main") {
                    uf.spec.notify_access = NotifyAccess::Main;
                } else if (e.value == "all") {
                    uf.spec.notify_access = NotifyAccess::All;
                } else {
                    add_diag(uf, Severity::Error, "FARO.E.UNIT.NOTIFYACCESS", e.line, key,
                             "NotifyAccess= supports main or all");
                }
            } else if (key == "WatchdogSec") {
                uf.spec.watchdog_sec = parse_sec(e.value, uf.spec.watchdog_sec);
                if (uf.spec.type != SvcType::Notify && uf.spec.watchdog_sec > 0) {
                    add_diag(uf, Severity::Warning, "FARO.W.UNIT.WATCHDOG", e.line, key,
                             "WatchdogSec= only takes effect with Type=notify");
                }
            } else if (key == "KillSignal") {
                uf.spec.kill_signal = e.value;
            } else if (key == "term-signal") {
                uf.spec.term_signal = e.value;
            } else if (key == "stop-command") {
                uf.spec.exec_stop = split_command(e.value);
            } else if (key == "failure-conditions") {
                if (e.value == "none") {
                    uf.spec.failure_conditions = FailureConditions::None;
                } else if (e.value == "process-stops") {
                    uf.spec.failure_conditions = FailureConditions::ProcessStops;
                } else if (e.value == "process-fails" || e.value.empty()) {
                    uf.spec.failure_conditions = FailureConditions::ProcessFails;
                } else {
                    add_diag(uf, Severity::Error, "FARO.E.UNIT.CONDITION", e.line, key,
                             "failure-conditions expects none, process-stops or process-fails: " + e.value);
                }
            } else if (key == "restart-delay") {
                uf.spec.restart_sec = parse_sec(e.value, uf.spec.restart_sec);
            } else if (key == "KillMode") {
                if (e.value == "control-group" || e.value == "cgroup") {
                    uf.spec.kill_mode = KillMode::ControlGroup;
                } else if (e.value == "mixed") {
                    uf.spec.kill_mode = KillMode::Mixed;
                } else if (e.value == "process") {
                    uf.spec.kill_mode = KillMode::Process;
                } else {
                    add_diag(uf, Severity::Error, "FARO.E.UNIT.KILLMODE", e.line, key,
                             "unsupported KillMode: " + e.value);
                }
            } else if (key == "SendSIGKILL") {
                uf.spec.send_sigkill = (e.value == "yes" || e.value == "true");
            } else if (key == "FinalKillSignal") {
                uf.spec.final_kill_signal = e.value;
            } else if (key == "TimeoutStopSec") {
                uf.spec.stop_timeout_sec = parse_sec(e.value, uf.spec.stop_timeout_sec);
            } else if (key == "TimeoutStartSec") {
                uf.spec.start_timeout_sec = parse_sec(e.value, uf.spec.start_timeout_sec);
            } else if (key == "UMask") {
                uf.spec.umask = static_cast<int>(std::strtol(e.value.c_str(), nullptr, 8));
            } else if (key == "Nice") {
                uf.spec.nice = parse_int(e.value, uf.spec.nice);
                if (uf.spec.nice < -20 || uf.spec.nice > 19) {
                    add_diag(uf, Severity::Error, "FARO.E.UNIT.NICE", e.line, key,
                             "Nice= must be between -20 and 19");
                    uf.spec.nice = 999;
                }
            } else if (key == "restart-limit-count") {
                uf.spec.restart_limit = parse_int(e.value, uf.spec.restart_limit);
            } else if (key == "run-in-cgroup") {
                uf.spec.cgroup_path = e.value;
                add_diag(uf, Severity::Info, "FARO.I.CGROUP.PLACEMENT", e.line, key,
                         "faro joins this existing leaf cgroup at start; it never creates or limits one");
            } else if (key == "start-timeout") {
                uf.spec.start_timeout_sec = parse_sec(e.value, uf.spec.start_timeout_sec);
            } else if (key == "PIDFile") {
                uf.spec.pid_file = e.value;
            } else if (key == "ChainTo") {
                uf.spec.chain_to = strip_unit_suffix(e.value);
            } else if (key == "AlwaysChain") {
                uf.spec.always_chain = (e.value == "yes" || e.value == "true");
            } else if (key == "stop-timeout") {
                add_diag(uf, Severity::Warning, "FARO.W.UNIT.NOT_IN_M0", e.line, key,
                         "stop-timeout= is recognised but not implemented in M0");
            } else {
                add_diag(uf, Severity::Warning, "FARO.W.UNIT.UNKNOWN", e.line, key,
                         "unknown or unimplemented [Service] directive");
            }
            continue;
        }

        if (sec == "Install") {
            if (key == "WantedBy") {
                uf.spec.install_wanted_by = e.value;
            } else {
                add_diag(uf, Severity::Warning, "FARO.W.UNIT.UNKNOWN", e.line, key,
                         "unknown or unimplemented [Install] directive");
            }
            continue;
        }

        if (sec == "Timer") {
            if (uf.kind != UnitKind::Timer) {
                add_diag(uf, Severity::Error, "FARO.E.UNIT.KIND", e.line, sec,
                         "[Timer] is only valid in a .timer unit");
            } else if (key == "OnBootSec") {
                uf.timer.on_boot_sec = parse_duration(e.value, -1);
            } else if (key == "OnStartupSec") {
                uf.timer.on_startup_sec = parse_duration(e.value, -1);
            } else if (key == "OnActiveSec") {
                uf.timer.on_active_sec = parse_duration(e.value, -1);
            } else if (key == "OnUnitActiveSec") {
                uf.timer.on_unit_active_sec = parse_duration(e.value, -1);
            } else if (key == "OnUnitInactiveSec") {
                uf.timer.on_unit_inactive_sec = parse_duration(e.value, -1);
            } else if (key == "OnCalendar") {
                uf.timer.on_calendar.push_back(e.value);
            } else if (key == "Unit") {
                uf.timer.unit = strip_unit_suffix(e.value);
            } else if (key == "AccuracySec") {
                uf.timer.accuracy_sec = parse_duration(e.value, 1.0);
            } else if (key == "RandomizedDelaySec") {
                uf.timer.randomized_sec = parse_duration(e.value, 0.0);
            } else if (key == "RemainAfterElapse") {
                uf.timer.remain_after_elapse = (e.value == "yes" || e.value == "true");
            } else if (key == "Persistent") {
                uf.timer.persistent = (e.value == "yes" || e.value == "true");
            } else {
                add_diag(uf, Severity::Warning, "FARO.W.UNIT.UNKNOWN", e.line, key,
                         "unknown or unimplemented [Timer] directive");
            }
            continue;
        }

        if (sec == "Socket") {
            if (uf.kind != UnitKind::Socket) {
                add_diag(uf, Severity::Error, "FARO.E.UNIT.KIND", e.line, sec,
                         "[Socket] is only valid in a .socket unit");
            } else if (key == "ListenStream") {
                uf.socket.listen.push_back({ListenKind::Stream, e.value});
            } else if (key == "ListenDatagram") {
                uf.socket.listen.push_back({ListenKind::Datagram, e.value});
            } else if (key == "ListenFIFO") {
                uf.socket.listen.push_back({ListenKind::Fifo, e.value});
            } else if (key == "ListenNetlink") {
                uf.socket.listen.push_back({ListenKind::Netlink, e.value});
            } else if (key == "ListenSequentialPacket") {
                uf.socket.listen.push_back({ListenKind::SeqPacket, e.value});
            } else if (key == "Accept") {
                uf.socket.accept = (e.value == "yes" || e.value == "true");
            } else if (key == "Service") {
                uf.socket.service = strip_unit_suffix(e.value);
            } else if (key == "SocketMode") {
                uf.socket.socket_mode = e.value;
            } else if (key == "ListenBacklog") {
                uf.socket.backlog = parse_int(e.value, uf.socket.backlog);
            } else if (key == "SocketUser") {
                int id = -1;
                if (parse_id(e.value, false, id)) {
                    uf.socket.uid = id;
                } else {
                    add_diag(uf, Severity::Error, "FARO.E.SOCKET.USER", e.line, key,
                             "cannot resolve SocketUser=: " + e.value);
                }
            } else if (key == "SocketGroup") {
                int id = -1;
                if (parse_id(e.value, true, id)) {
                    uf.socket.gid = id;
                } else {
                    add_diag(uf, Severity::Error, "FARO.E.SOCKET.GROUP", e.line, key,
                             "cannot resolve SocketGroup=: " + e.value);
                }
            } else if (key == "ReusePort") {
                uf.socket.reuse_port = (e.value == "yes" || e.value == "true");
            } else if (key == "FreeBind") {
                uf.socket.free_bind = (e.value == "yes" || e.value == "true");
            } else if (key == "PassCredentials") {
                uf.socket.pass_credentials = (e.value == "yes" || e.value == "true");
            } else if (key == "BindIPv6Only") {
                if (e.value == "both") {
                    uf.socket.v6_only = V6Only::Both;
                } else if (e.value == "ipv6-only") {
                    uf.socket.v6_only = V6Only::Ipv6Only;
                } else if (e.value == "default") {
                    uf.socket.v6_only = V6Only::Default;
                } else {
                    add_diag(uf, Severity::Warning, "FARO.W.SOCKET.V6ONLY", e.line, key,
                             "BindIPv6Only= expects default, both or ipv6-only");
                }
            } else if (key == "FileDescriptorName") {
                uf.socket.file_descriptor_name = e.value;
            } else if (key == "Symlinks") {
                uf.socket.symlinks = split_ws(e.value);
            } else {
                add_diag(uf, Severity::Warning, "FARO.W.UNIT.UNKNOWN", e.line, key,
                         "unknown or unimplemented [Socket] directive");
            }
            continue;
        }

        if (uf.kind == UnitKind::Socket && sec == "Service") {
            add_diag(uf, Severity::Error, "FARO.E.UNIT.KIND", e.line, sec,
                     "[Service] is not valid in a .socket unit");
            continue;
        }

        if ((uf.kind == UnitKind::Timer || uf.kind == UnitKind::Target) && sec == "Service") {
            add_diag(uf, Severity::Error, "FARO.E.UNIT.KIND", e.line, sec,
                     "[Service] is not valid in a .timer unit");
            continue;
        }

        add_diag(uf, Severity::Warning, "FARO.W.UNIT.SECTION", e.line, sec,
                 "unknown section");
    }

    if (uf.kind == UnitKind::Timer) {
        if (uf.timer.on_boot_sec < 0 && uf.timer.on_startup_sec < 0 &&
            uf.timer.on_active_sec < 0 && uf.timer.on_unit_active_sec < 0 &&
            uf.timer.on_unit_inactive_sec < 0 && uf.timer.on_calendar.empty()) {
            add_diag(uf, Severity::Error, "FARO.E.TIMER.EMPTY", 0, "",
                     "timer needs at least one of OnBootSec=/OnStartupSec=/"
                     "OnActiveSec=/OnUnitActiveSec=/OnUnitInactiveSec=/OnCalendar=");
        }
        if (uf.timer.unit.empty()) {
            uf.timer.unit = uf.name;
        }
        if (uf.timer.persistent && uf.timer.on_calendar.empty()) {
            add_diag(uf, Severity::Warning, "FARO.W.TIMER.PERSISTENT", 0, "Persistent",
                     "Persistent= only applies to OnCalendar= timers");
        }
        if (!uf.spec.exec_start.empty()) {
            add_diag(uf, Severity::Error, "FARO.E.TIMER.EXEC", 0, "ExecStart",
                     "ExecStart= is not valid in a .timer unit; put it in the service");
        }
    } else if (uf.kind == UnitKind::Socket) {
        if (uf.socket.listen.size() > 4) {
            add_diag(uf, Severity::Error, "FARO.E.SOCKET.MANY", 0, "",
                     "at most 4 listen sockets per unit are supported");
        }
        if (!uf.socket.symlinks.empty()) {
            for (const SocketListen &l : uf.socket.listen) {
                if (l.kind != ListenKind::Stream && l.kind != ListenKind::Datagram &&
                    l.kind != ListenKind::SeqPacket) {
                    add_diag(uf, Severity::Error, "FARO.E.SOCKET.SYMLINK", 0, "Symlinks",
                             "Symlinks= needs unix socket listeners");
                } else if (l.address.empty() || l.address[0] != '/') {
                    add_diag(uf, Severity::Error, "FARO.E.SOCKET.SYMLINK", 0, "Symlinks",
                             "Symlinks= needs absolute unix socket paths");
                }
            }
        }
        if (uf.socket.listen.empty()) {
            add_diag(uf, Severity::Error, "FARO.E.SOCKET.EMPTY", 0, "",
                     "socket needs at least one ListenStream=/ListenDatagram=/ListenFIFO=");
        }
        if (uf.socket.service.empty()) {
            uf.socket.service = uf.name;
        }
        if (uf.socket.accept) {
            if (uf.socket.listen.size() != 1) {
                add_diag(uf, Severity::Error, "FARO.E.SOCKET.ACCEPT", 0, "Accept",
                         "Accept=yes requires exactly one Listen directive");
            }
            for (const auto &l : uf.socket.listen) {
                if (l.kind != ListenKind::Stream) {
                    add_diag(uf, Severity::Error, "FARO.E.SOCKET.ACCEPT", 0, "Accept",
                             "Accept=yes is only defined for stream sockets");
                }
            }
        }
        if (!uf.spec.exec_start.empty()) {
            add_diag(uf, Severity::Error, "FARO.E.SOCKET.EXEC", 0, "ExecStart",
                     "ExecStart= is not valid in a .socket unit; put it in the service");
        }
    } else if (uf.kind == UnitKind::Mount) {
        if (uf.mount.what.empty()) {
            add_diag(uf, Severity::Error, "FARO.E.MOUNT.WHAT", 0, "what",
                     "mount unit needs what=");
        }
        if (uf.mount.where.empty()) {
            add_diag(uf, Severity::Error, "FARO.E.MOUNT.WHERE", 0, "where",
                     "mount unit needs where=");
        } else if (uf.mount.where[0] != '/') {
            add_diag(uf, Severity::Error, "FARO.E.MOUNT.WHERE", 0, "where",
                     "where= must be an absolute path");
        } else if (path_has_dot_component(uf.mount.where)) {
            add_diag(uf, Severity::Error, "FARO.E.MOUNT.WHERE", 0, "where",
                     "where= must not contain '.' or '..' path components");
        }
        if (!uf.spec.exec_start.empty()) {
            add_diag(uf, Severity::Error, "FARO.E.MOUNT.EXEC", 0, "command",
                     "command= is not valid in a .mount unit");
        }
    } else if (uf.kind == UnitKind::Swap) {
        if (uf.swap.what.empty()) {
            add_diag(uf, Severity::Error, "FARO.E.SWAP.WHAT", 0, "what",
                     "swap unit needs what=");
        } else if (uf.swap.what[0] == '/' && path_has_dot_component(uf.swap.what)) {
            add_diag(uf, Severity::Error, "FARO.E.SWAP.WHAT", 0, "what",
                     "swap file path must not contain '.' or '..' path components");
        }
        if (!uf.spec.exec_start.empty()) {
            add_diag(uf, Severity::Error, "FARO.E.SWAP.EXEC", 0, "command",
                     "command= is not valid in a .swap unit");
        }
    } else if (uf.kind == UnitKind::Service && uf.spec.exec_start.empty() &&
               uf.spec.type != SvcType::Triggered) {
        add_diag(uf, Severity::Error, "FARO.E.UNIT.EXEC", 0, "ExecStart",
                 "command= is required for this service type");
    }
    if (uf.spec.type == SvcType::BgProcess && uf.spec.pid_file.empty()) {
        add_diag(uf, Severity::Error, "FARO.E.UNIT.PIDFILE", 0, "pid-file",
                 "pid-file= is required for a bgprocess service");
    }
    return uf;
}

}  // namespace faro
