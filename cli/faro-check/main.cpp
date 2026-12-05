// Faro — faro-check unit linter.
// SPDX-License-Identifier: MIT
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include "manager/cgroup.hpp"
#include "manager/timer.hpp"
#include "unit/unit.hpp"

namespace {

namespace fs = std::filesystem;

struct Graph {
    std::map<std::string, faro::UnitFile> units;
    std::map<std::string, std::vector<std::string>> edges;
};

std::string resolve_key(const Graph &g, const std::string &name)
{
    if (g.units.count(name) != 0) {
        return name;
    }
    std::string norm = faro::strip_unit_suffix(name);

    if (name != norm) {
        /* An explicit suffix that is not present is a genuinely missing
         * dependency; do not silently fall back to another kind. */
        return "";
    }
    static const char *const kinds[] = {".service", ".target", ".socket", ".timer",
                                        ".mount", ".swap"};
    for (const char *suffix : kinds) {
        std::string key = norm + suffix;

        if (g.units.count(key) != 0) {
            return key;
        }
    }
    return "";
}

int visit(const std::string &name, Graph &g, std::map<std::string, int> &state,
          std::vector<std::string> &stack, std::vector<std::string> &cycle)
{
    state[name] = 1;
    stack.push_back(name);
    for (const auto &dep : g.edges[name]) {
        if (g.units.count(dep) == 0) {
            continue;
        }
        int s = state[dep];
        if (s == 0) {
            if (visit(dep, g, state, stack, cycle) != 0) {
                return 1;
            }
        } else if (s == 1) {
            size_t start = 0;
            for (size_t i = 0; i < stack.size(); i++) {
                if (stack[i] == dep) {
                    start = i;
                    break;
                }
            }
            cycle.assign(stack.begin() + static_cast<long>(start), stack.end());
            cycle.push_back(dep);
            return 1;
        }
    }
    stack.pop_back();
    state[name] = 2;
    return 0;
}

bool add_paths(const std::string &path, std::vector<std::string> &out)
{
    std::error_code ec;

    if (fs::is_directory(path, ec)) {
        for (const auto &entry : fs::directory_iterator(path, ec)) {
            std::string name = entry.path().filename().string();
            bool regular = entry.is_regular_file(ec);

            if (ec) {
                ec.clear();
                continue;
            }
            bool suffixed =
                (name.size() > 8 && name.compare(name.size() - 8, 8, ".service") == 0) ||
                (name.size() > 6 && name.compare(name.size() - 6, 6, ".timer") == 0) ||
                (name.size() > 7 && name.compare(name.size() - 7, 7, ".socket") == 0) ||
                (name.size() > 7 && name.compare(name.size() - 7, 7, ".target") == 0) ||
                (name.size() > 6 && name.compare(name.size() - 6, 6, ".mount") == 0) ||
                (name.size() > 5 && name.compare(name.size() - 5, 5, ".swap") == 0);

            if (regular && (suffixed || name.find('.') == std::string::npos)) {
                out.push_back(entry.path().string());
            }
        }
        return true;
    }
    if (fs::exists(path, ec)) {
        out.push_back(path);
        return true;
    }
    std::fprintf(stderr, "faro-check: no such file or directory: %s\n", path.c_str());
    return false;
}

}  // namespace

int main(int argc, char **argv)
{
    std::vector<std::string> paths;
    bool quiet = false;

    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];

        if (arg == "--quiet" || arg == "-q") {
            quiet = true;
        } else if (arg == "--help" || arg == "-h") {
            std::printf("usage: faro-check [--quiet] <unit-file-or-dir>...\n");
            return 0;
        } else {
            paths.push_back(arg);
        }
    }
    if (paths.empty()) {
        std::fprintf(stderr, "faro-check: missing unit file or directory (try --help)\n");
        return 2;
    }

    Graph g;
    int errors = 0;
    int warnings = 0;
    int checked = 0;

    for (const auto &p : paths) {
        std::vector<std::string> files;

        if (!add_paths(p, files)) {
            return 2;
        }
        for (const auto &file : files) {
            faro::UnitFile uf = faro::parse_unit_file(file);

            checked++;
            for (const auto &d : uf.diags) {
                if (!quiet || d.sev == faro::Severity::Error) {
                    std::printf("%s:%d: %s %s [%s]: %s\n", file.c_str(), d.line,
                                faro::severity_name(d.sev), d.code.c_str(), d.key.c_str(),
                                d.message.c_str());
                }
                if (d.sev == faro::Severity::Error) {
                    errors++;
                } else if (d.sev == faro::Severity::Warning) {
                    warnings++;
                }
            }
            for (const std::string &cal : uf.timer.on_calendar) {
                std::string cal_err;

                if (!faro::timer_calendar_valid(cal, cal_err)) {
                    std::printf("%s: ERROR FARO.E.TIMER.CALENDAR [OnCalendar]: %s\n",
                                file.c_str(), cal_err.c_str());
                    errors++;
                }
            }
            if (!uf.spec.cgroup_path.empty()) {
                std::string cg_err;

                if (!faro::cgroup_path_valid(uf.spec.cgroup_path, cg_err)) {
                    std::printf("%s: ERROR FARO.E.CGROUP.PATH [run-in-cgroup]: %s\n",
                                file.c_str(), cg_err.c_str());
                    errors++;
                }
            }
            if (g.units.count(uf.name + faro::kind_suffix(uf.kind)) != 0) {
                std::printf("%s: ERROR FARO.E.UNIT.DUPLICATE: duplicate unit name %s\n",
                            file.c_str(), uf.name.c_str());
                errors++;
                continue;
            }
            g.units[uf.name + faro::kind_suffix(uf.kind)] = std::move(uf);
        }
    }

    for (auto &kv : g.units) {
        const std::string &key = kv.first;
        auto &uf = kv.second;
        const auto &spec = uf.spec;

        auto link = [&](const std::vector<std::string> &names) {
            for (const auto &n : names) {
                std::string dep = resolve_key(g, n);

                if (dep.empty()) {
                    std::printf("%s: ERROR FARO.E.UNIT.MISSING_DEP [%s]: required unit not found\n",
                                uf.path.c_str(), n.c_str());
                    errors++;
                    continue;
                }
                g.edges[key].push_back(dep);
            }
        };
        link(spec.requires_names);
        link(spec.wants_names);
        link(spec.after_names);
    }

    std::map<std::string, int> state;
    for (const auto &kv : g.units) {
        if (state[kv.first] != 0) {
            continue;
        }
        std::vector<std::string> stack;
        std::vector<std::string> cycle;

        if (visit(kv.first, g, state, stack, cycle) != 0) {
            std::string text;
            for (size_t i = 0; i < cycle.size(); i++) {
                if (i > 0) {
                    text += " -> ";
                }
                text += cycle[i];
            }
            std::printf("%s: ERROR FARO.E.UNIT.CYCLE: dependency cycle: %s\n",
                        kv.second.path.c_str(), text.c_str());
            errors++;
        }
    }

    std::printf("faro-check: %d unit(s) checked, %d error(s), %d warning(s)\n", checked,
                errors, warnings);
    return (errors != 0) ? 1 : 0;
}
