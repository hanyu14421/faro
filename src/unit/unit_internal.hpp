// Faro — unit parser internal interfaces.
// SPDX-License-Identifier: MIT
#pragma once

#include <string>
#include <vector>

#include "unit/ini.hpp"
#include "unit/unit.hpp"

namespace faro {

namespace unit_detail {

void add_diag(UnitFile &uf, Severity sev, const char *code, int line,
              const std::string &key, const std::string &message);
std::vector<std::string> split_list(const std::string &value);
std::vector<std::string> split_command(const std::string &value, bool *ok = nullptr);
bool is_sandbox_key(const std::string &key);
std::vector<std::string> split_ws(const std::string &text);
bool parse_id(const std::string &text, bool group, int &out);
int parse_int(const std::string &text, int fallback);
int parse_signed_int(const std::string &text, int fallback);
bool parse_octal(const std::string &text, int &out, int max_value);
int parse_sec_value(UnitFile &uf, const IniEntry &entry, int fallback);
std::vector<std::string> parse_command_value(UnitFile &uf, const IniEntry &entry);
void append_socket_listener(UnitFile &uf, const IniEntry &entry, ListenKind kind);
int parse_sec(const std::string &text, int fallback, bool *ok = nullptr);
double parse_duration(const std::string &text, double fallback, bool *ok = nullptr);
bool ends_with(const std::string &s, const char *suffix);
std::string trim_copy(const std::string &s);
std::string lower_copy(const std::string &s);
std::string scalar_value(const std::string &raw);
bool bool_value(const std::string &raw);
bool parse_capability_iab(const std::string &text, CapabilityIab &out,
                          std::string &err);
bool parse_securebits(const std::string &text, unsigned long &out,
                      std::string &err);

struct RawEntry {
    int line = 0;
    std::string key;
    std::string value;
    bool append = false;
};

std::vector<RawEntry> parse_dinit_lines(const std::string &text,
                                        std::vector<IniProblem> &problems);

}  // namespace unit_detail

void apply_ini(UnitFile &uf, const Ini &ini);

}  // namespace faro
