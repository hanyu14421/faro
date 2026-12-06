// Faro — dinit flat-syntax line reader.
// SPDX-License-Identifier: MIT
#include "unit/unit_internal.hpp"

namespace faro {
namespace unit_detail {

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
            if (c == '#' && (i == 0 || line[i - 1] == ' ' || line[i - 1] == '\t')) {
                line.resize(i);
                break;
            }
        }

        quote = false;
        qch = '\0';
        escaped = false;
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


}  // namespace unit_detail
}  // namespace faro
