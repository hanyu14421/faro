// Faro — shared mount helpers used by mount units and fstab import.
// SPDX-License-Identifier: MIT
#pragma once

#include <string>
#include <vector>

namespace faro {

struct MountArgs {
    unsigned long flags = 0;
    std::string data;
};

bool is_mount_point(const std::string &where);
int mkdir_p(const std::string &path);
std::vector<std::string> split_commas(const std::string &s);
bool starts_with(const std::string &s, const char *p);
bool has_option(const std::string &options, const char *name);
bool is_network_fstype(const std::string &fstype);
bool has_remount_options(const std::string &options);
bool parse_mount_options(const std::string &options, MountArgs &args);
int do_mount(const MountSpec &spec);
std::string escape_mount_name(const std::string &where);
std::string decode_fstab_field(const std::string &s);
std::vector<std::string> fstab_fields(const std::string &line);
std::string normalized_mount_path(const std::string &path);

}  // namespace faro
