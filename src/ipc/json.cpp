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
    } else if (cp < 0x10000u) {
        out.push_back(static_cast<char>(0xe0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3fu)));
    } else {
        out.push_back(static_cast<char>(0xf0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3fu)));
    }
}

/* Reads exactly four hex digits; returns false on any non-hex byte. */
bool read_hex4(std::string_view line, size_t &i, unsigned int &cp)
{
    if (i + 4 > line.size()) {
        return false;
    }
    cp = 0;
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
    return true;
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
            unsigned int cp = 0;

            if (!read_hex4(line, i, cp)) {
                return false;
            }
            if (cp >= 0xdc00u && cp <= 0xdfffu) {
                return false;   /* lone low surrogate */
            }
            if (cp >= 0xd800u && cp <= 0xdbffu) {
                /* A high surrogate is only valid as the first half of a
                 * surrogate pair: \uD800..\uDBFF \uDC00..\uDFFF. */
                unsigned int low = 0;

                if (i + 2 > line.size() || line[i] != '\\' ||
                    line[i + 1] != 'u') {
                    return false;
                }
                i += 2;
                if (!read_hex4(line, i, low) ||
                    low < 0xdc00u || low > 0xdfffu) {
                    return false;
                }
                cp = 0x10000u + ((cp - 0xd800u) << 10) + (low - 0xdc00u);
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
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t' ||
                               line[i] == '\r' || line[i] == '\n')) {
        i++;
    }
}

bool valid_scalar(std::string_view v)
{
    if (v == "true" || v == "false" || v == "null") {
        return true;
    }
    size_t i = 0;

    if (i < v.size() && v[i] == '-') {
        i++;
    }
    if (i >= v.size()) {
        return false;
    }
    if (v[i] == '0') {
        i++;
    } else {
        if (v[i] < '1' || v[i] > '9') {
            return false;
        }
        while (i < v.size() && v[i] >= '0' && v[i] <= '9') {
            i++;
        }
    }
    if (i < v.size() && v[i] == '.') {
        i++;
        size_t digits = i;

        while (i < v.size() && v[i] >= '0' && v[i] <= '9') {
            i++;
        }
        if (i == digits) {
            return false;
        }
    }
    if (i < v.size() && (v[i] == 'e' || v[i] == 'E')) {
        i++;
        if (i < v.size() && (v[i] == '+' || v[i] == '-')) {
            i++;
        }
        size_t digits = i;

        while (i < v.size() && v[i] >= '0' && v[i] <= '9') {
            i++;
        }
        if (i == digits) {
            return false;
        }
    }
    return i == v.size();
}

/* Strict recursive value validation.  It accepts every JSON value form so
 * an array's contents cannot hide a malformed token behind bracket-depth
 * scanning.  The depth bound keeps a hostile request from exhausting the
 * parser stack. */
bool skip_value(std::string_view line, size_t &i, int depth);

bool skip_object(std::string_view line, size_t &i, int depth)
{
    if (i >= line.size() || line[i] != '{') {
        return false;
    }
    i++;
    skip_ws(line, i);
    if (i < line.size() && line[i] == '}') {
        i++;
        return true;
    }
    for (;;) {
        std::string key;

        skip_ws(line, i);
        if (!read_string(line, i, key)) {
            return false;
        }
        skip_ws(line, i);
        if (i >= line.size() || line[i] != ':') {
            return false;
        }
        i++;
        if (!skip_value(line, i, depth + 1)) {
            return false;
        }
        skip_ws(line, i);
        if (i >= line.size()) {
            return false;
        }
        if (line[i] == ',') {
            i++;
            skip_ws(line, i);
            if (i < line.size() && line[i] == '}') {
                return false;   /* trailing comma */
            }
            continue;
        }
        if (line[i] == '}') {
            i++;
            return true;
        }
        return false;
    }
}

bool skip_array(std::string_view line, size_t &i, int depth)
{
    if (i >= line.size() || line[i] != '[') {
        return false;
    }
    i++;
    skip_ws(line, i);
    if (i < line.size() && line[i] == ']') {
        i++;
        return true;
    }
    for (;;) {
        if (!skip_value(line, i, depth + 1)) {
            return false;
        }
        skip_ws(line, i);
        if (i >= line.size()) {
            return false;
        }
        if (line[i] == ',') {
            i++;
            skip_ws(line, i);
            if (i < line.size() && line[i] == ']') {
                return false;   /* trailing comma */
            }
            continue;
        }
        if (line[i] == ']') {
            i++;
            return true;
        }
        return false;
    }
}

bool skip_value(std::string_view line, size_t &i, int depth)
{
    if (depth > 64) {
        return false;
    }
    skip_ws(line, i);
    if (i >= line.size()) {
        return false;
    }
    if (line[i] == '"') {
        std::string ignored;

        return read_string(line, i, ignored);
    }
    if (line[i] == '[') {
        return skip_array(line, i, depth);
    }
    if (line[i] == '{') {
        return skip_object(line, i, depth);
    }
    size_t start = i;

    while (i < line.size() && line[i] != ',' && line[i] != ']' &&
           line[i] != '}' && line[i] != ' ' && line[i] != '\t' &&
           line[i] != '\r' && line[i] != '\n') {
        i++;
    }
    return valid_scalar(line.substr(start, i - start));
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
        } else {
            /* Arrays, nested objects and scalars are all checked by the
             * recursive validator, so malformed content inside an array is
             * rejected instead of copied verbatim. */
            size_t start = i;

            if (!skip_value(line, i, 0)) {
                return false;
            }
            value.assign(line.substr(start, i - start));
        }
        if (value.empty() && line[i - 1] != '"') {
            return false;
        }
        out[key] = value;
        skip_ws(line, i);
        if (i < line.size() && line[i] == ',') {
            i++;
            skip_ws(line, i);
            if (i < line.size() && line[i] == '}') {
                return false;   /* trailing comma in the object */
            }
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
