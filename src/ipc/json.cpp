// Faro — minimal JSON helpers.
// SPDX-License-Identifier: MIT
#include "ipc/json.hpp"

namespace faro {
namespace {

void append_escaped(std::string &out, std::string_view s)
{
    out.push_back('"');
    for (char c : s) {
        switch (c) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (static_cast<unsigned char>(c) < 0x20u) {
                static const char hex[] = "0123456789abcdef";
                out += "\\u00";
                out.push_back(hex[(static_cast<unsigned char>(c) >> 4) & 0x0fu]);
                out.push_back(hex[static_cast<unsigned char>(c) & 0x0fu]);
            } else {
                out.push_back(c);
            }
            break;
        }
    }
    out.push_back('"');
}

bool read_string(std::string_view line, size_t &i, std::string &out)
{
    if (i >= line.size() || line[i] != '"') {
        return false;
    }
    i++;
    out.clear();
    while (i < line.size()) {
        char c = line[i++];
        if (c == '"') {
            return true;
        }
        if (c != '\\') {
            out.push_back(c);
            continue;
        }
        if (i >= line.size()) {
            return false;
        }
        char e = line[i++];
        switch (e) {
        case 'n':
            out.push_back('\n');
            break;
        case 'r':
            out.push_back('\r');
            break;
        case 't':
            out.push_back('\t');
            break;
        case '"':
        case '\\':
        case '/':
            out.push_back(e);
            break;
        default:
            out.push_back(e);
            break;
        }
    }
    return false;
}

void skip_ws(std::string_view line, size_t &i)
{
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t' || line[i] == '\r')) {
        i++;
    }
}

}  // namespace

bool parse_object(std::string_view line, Fields &out)
{
    size_t i = 0;

    out.clear();
    skip_ws(line, i);
    if (i >= line.size() || line[i] != '{') {
        return false;
    }
    i++;

    for (;;) {
        std::string key;
        std::string value;

        skip_ws(line, i);
        if (i < line.size() && line[i] == '}') {
            return true;
        }
        if (!read_string(line, i, key)) {
            return false;
        }
        skip_ws(line, i);
        if (i >= line.size() || line[i] != ':') {
            return false;
        }
        i++;
        skip_ws(line, i);
        if (i >= line.size()) {
            return false;
        }
        if (line[i] == '"') {
            if (!read_string(line, i, value)) {
                return false;
            }
        } else if (line[i] == '[') {
            size_t start = i;
            int depth = 0;
            bool in_str = false;

            while (i < line.size()) {
                char c = line[i];

                if (in_str) {
                    if (c == '\\') {
                        i += 2;
                        continue;
                    }
                    if (c == '"') {
                        in_str = false;
                    }
                } else if (c == '"') {
                    in_str = true;
                } else if (c == '[') {
                    depth++;
                } else if (c == ']') {
                    depth--;
                    if (depth == 0) {
                        i++;
                        break;
                    }
                }
                i++;
            }
            value.assign(line.substr(start, i - start));
        } else {
            size_t start = i;
            while (i < line.size() && line[i] != ',' && line[i] != '}') {
                i++;
            }
            value.assign(line.substr(start, i - start));
            while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) {
                value.pop_back();
            }
        }
        out[key] = value;
        skip_ws(line, i);
        if (i < line.size() && line[i] == ',') {
            i++;
            continue;
        }
        if (i < line.size() && line[i] == '}') {
            return true;
        }
        return false;
    }
}

std::string quote(std::string_view s)
{
    std::string out;

    append_escaped(out, s);
    return out;
}

std::string make_object(std::initializer_list<std::pair<std::string, std::string>> kv)
{
    std::string out = "{";
    bool first = true;

    for (const auto &item : kv) {
        if (!first) {
            out.push_back(',');
        }
        first = false;
        append_escaped(out, item.first);
        out.push_back(':');
        append_escaped(out, item.second);
    }
    out.push_back('}');
    return out;
}

}  // namespace faro
