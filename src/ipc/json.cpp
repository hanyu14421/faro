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

void append_utf8(std::string &out, unsigned int cp)
{
    if (cp < 0x80u) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800u) {
        out.push_back(static_cast<char>(0xc0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3fu)));
    } else {
        out.push_back(static_cast<char>(0xe0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3fu)));
    }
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
        if (static_cast<unsigned char>(c) < 0x20u) {
            return false;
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
        case 'b':
            out.push_back('\b');
            break;
        case 'f':
            out.push_back('\f');
            break;
        case '"':
        case '\\':
        case '/':
            out.push_back(e);
            break;
        case 'u': {
            if (i + 4 > line.size()) {
                return false;
            }
            unsigned int cp = 0;
            for (size_t n = 0; n < 4; n++) {
                char h = line[i++];
                unsigned int digit;
                if (h >= '0' && h <= '9') {
                    digit = static_cast<unsigned int>(h - '0');
                } else if (h >= 'a' && h <= 'f') {
                    digit = static_cast<unsigned int>(h - 'a' + 10);
                } else if (h >= 'A' && h <= 'F') {
                    digit = static_cast<unsigned int>(h - 'A' + 10);
                } else {
                    return false;
                }
                cp = (cp << 4) | digit;
            }
            if (cp >= 0xd800u && cp <= 0xdfffu) {
                return false;
            }
            append_utf8(out, cp);
            break;
        }
        default:
            return false;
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
            i++;
            skip_ws(line, i);
            return i == line.size();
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
                        if (i + 1 >= line.size()) {
                            return false;
                        }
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
            if (depth != 0 || in_str) {
                return false;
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
        if (value.empty() && line[i - 1] != '"') {
            return false;
        }
        out[key] = value;
        skip_ws(line, i);
        if (i < line.size() && line[i] == ',') {
            i++;
            continue;
        }
        if (i < line.size() && line[i] == '}') {
            i++;
            skip_ws(line, i);
            return i == line.size();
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
