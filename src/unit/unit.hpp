// Faro — unit model and parser.
// SPDX-License-Identifier: MIT
#pragma once

#include <string>
#include <utility>
#include <vector>

namespace faro {

enum class Severity { Info, Warning, Error };

struct Diag {
    Severity sev = Severity::Info;
    std::string code;
    std::string file;
    int line = 0;
    std::string key;
    std::string message;
};

enum class SvcType { Process, Scripted };
enum class RestartPolicy { No, OnFailure, Always };

struct ServiceSpec {
    std::string name;
    std::string description;
    SvcType type = SvcType::Process;

    std::vector<std::string> exec_start;
    std::vector<std::string> exec_start_pre;
    std::vector<std::string> exec_start_post;
    std::vector<std::string> exec_stop;
    std::string working_dir;
    std::string user;
    std::string group;

    std::vector<std::string> env_files;
    std::vector<std::pair<std::string, std::string>> env;

    std::vector<std::string> requires_names;
    std::vector<std::string> wants_names;
    std::vector<std::string> after_names;

    RestartPolicy restart = RestartPolicy::No;
    int restart_sec = 1;
    int restart_limit = 5;
    bool remain_after_exit = false;

    std::string kill_signal;
    std::string term_signal;
    std::string failure_conditions;
    int stop_timeout_sec = 10;

    std::string cgroup_path;
    std::string install_wanted_by;
};

struct UnitFile {
    std::string name;   // without the .service suffix
    std::string path;
    ServiceSpec spec;
    std::vector<Diag> diags;

    bool ok() const;
};

UnitFile parse_unit_file(const std::string &path);

std::string strip_unit_suffix(const std::string &name);
std::string base_name(const std::string &path);
const char *severity_name(Severity sev);
const char *type_name(SvcType type);

}  // namespace faro
