// Faro — OnCalendar: weekday/date/time fields with lists, ranges and steps.
// Grammar (systemd-compatible subset):
//   [Weekday] [YYYY-]MM-DD [HH:MM[:SS]]     any field may be '*', a list
//   ('a,b'), a range ('a-b'), or a step ('a/N', 'a-b/N'). Aliases such as
//   minutely/hourly/daily/weekly/monthly/yearly are expanded to that grammar.
// SPDX-License-Identifier: MIT
#include "manager/timer.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <ctime>
#include <initializer_list>
#include <string>
#include <vector>

namespace faro {
namespace {

// One numeric field: any value plus explicit ranges with a step. Ranges are
// normalized to [lo, hi]; `last` is only meaningful for the day-of-month.
struct Field {
    bool any = false;
    bool last = false;
    std::vector<std::pair<int, int>> ranges;  // inclusive, with step in `step`

    std::vector<int> steps;  // parallel to ranges (1 when unset)

    bool matches(int v) const
    {
        if (any) {
            return true;
        }
        for (size_t i = 0; i < ranges.size(); i++) {
            int a = ranges[i].first;
            int b = ranges[i].second;
            int st = steps[i];

            if (v >= a && v <= b && ((v - a) % st) == 0) {
                return true;
            }
        }
        return false;
    }

    int max_value() const
    {
        int out = -1;

        if (any) {
            return 9999;
        }
        for (const auto &range : ranges) {
            out = std::max(out, range.second);
        }
        return out;
    }
};

struct CalSpec {
    Field weekday;  // 0=Sunday .. 6=Saturday, matching struct tm
    Field year;     // full year, e.g. 2026
    Field month;    // 1..12
    Field day;      // 1..31, plus `last`
    Field hour;     // 0..23
    Field minute;   // 0..59
    Field second;   // 0..59
};

const char *const k_weekdays[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};

std::string lower(const std::string &s)
{
    std::string r = s;

    for (char &c : r) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return r;
}

bool parse_number(const std::string &s, int &out)
{
    if (s.empty() || s.size() > 6) {
        return false;
    }
    int v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') {
            return false;
        }
        v = v * 10 + (c - '0');
    }
    out = v;
    return true;
}

std::vector<std::string> split(const std::string &s, char sep)
{
    std::vector<std::string> out;
    size_t start = 0;

    while (true) {
        size_t pos = s.find(sep, start);

        if (pos == std::string::npos) {
            out.push_back(s.substr(start));
            break;
        }
        out.push_back(s.substr(start, pos - start));
        start = pos + 1;
    }
    return out;
}

// Parses "5", "1-5", "1-5/2", "*/3", "*" into a Field. `base`/`max` bound the
// domain; `weekday` maps names and 1..7 (Mon..Sun) onto struct tm numbering.
bool parse_field(const std::string &text, int base, int max, Field &out,
                 bool weekday, bool allow_last, std::string &err)
{
    if (text.empty()) {
        err = "empty calendar field";
        return false;
    }
    std::vector<std::string> items = split(text, ',');
    for (const std::string &raw : items) {
        std::string item = raw;
        int step = 1;

        if (item.empty()) {
            err = "empty element in calendar list: " + text;
            return false;
        }
        size_t slash = item.find('/');

        if (slash != std::string::npos) {
            if (!parse_number(item.substr(slash + 1), step) || step <= 0) {
                err = "bad step in calendar field: " + text;
                return false;
            }
            item = item.substr(0, slash);
            if (item.empty()) {
                item = "*";
            }
        }
        if (allow_last && item == "last" && slash == std::string::npos) {
            out.last = true;
            continue;
        }
        if (item == "*") {
            if (slash == std::string::npos) {
                out.any = true;
            } else {
                out.ranges.push_back({base, max});
                out.steps.push_back(step);
            }
            continue;
        }
        // systemd spells ranges with '..'; 'a-b' is accepted as a shorthand.
        size_t dots = item.find("..");
        if (dots != std::string::npos) {
            item = item.substr(0, dots) + "-" + item.substr(dots + 2);
        }
        std::vector<std::string> ends = split(item, '-');

        if (ends.size() > 2 || ends.empty()) {
            err = "bad range in calendar field: " + text;
            return false;
        }
        int a = 0;
        int b = 0;

        if (weekday) {
            // Name, name range, or 1..7 where 1 is Monday.
            auto to_tm = [](const std::string &n, int &v) {
                std::string l = lower(n);
                for (int i = 0; i < 7; i++) {
                    if (l == lower(k_weekdays[i])) {
                        v = i;
                        return true;
                    }
                }
                int num = 0;
                if (!parse_number(n, num) || num < 1 || num > 7) {
                    return false;
                }
                v = num % 7;  // 7 -> Sunday
                return true;
            };
            if (!to_tm(ends[0], a)) {
                err = "bad weekday in OnCalendar: " + text;
                return false;
            }
            b = a;
            if (ends.size() == 2 && !to_tm(ends[1], b)) {
                err = "bad weekday range in OnCalendar: " + text;
                return false;
            }
            // A range crossing Sunday wraps: expand instead of ordering by value.
            if (b < a) {
                std::vector<int> values;
                int v = a;
                while (true) {
                    values.push_back(v);
                    if (v == b) {
                        break;
                    }
                    v = (v == 6) ? 0 : v + 1;
                }
                for (size_t i = 0; i < values.size(); i++) {
                    if (i % static_cast<size_t>(step) == 0) {
                        out.ranges.push_back({values[i], values[i]});
                        out.steps.push_back(1);
                    }
                }
                continue;
            }
        } else {
            if (!parse_number(ends[0], a)) {
                err = "bad number in calendar field: " + text;
                return false;
            }
            b = a;
            if (ends.size() == 2 && !parse_number(ends[1], b)) {
                err = "bad range end in calendar field: " + text;
                return false;
            }
        }
        if (a > b) {
            std::swap(a, b);
        }
        if (a < base || b > max) {
            err = "calendar value out of range in: " + text;
            return false;
        }
        out.ranges.push_back({a, b});
        out.steps.push_back(step);
    }
    return true;
}

bool parse_date(const std::string &text, CalSpec &spec, std::string &err)
{
    // Year and month cannot contain '-' ranges; the day field may ("1-15").
    size_t first = text.find('-');
    if (first == std::string::npos) {
        err = "bad date in OnCalendar: " + text;
        return false;
    }
    size_t second = text.find('-', first + 1);
    if (second == std::string::npos) {
        err = "bad date in OnCalendar: " + text;
        return false;
    }
    std::string year = text.substr(0, first);
    std::string month = text.substr(first + 1, second - first - 1);
    std::string day = text.substr(second + 1);
    return parse_field(year, 0, 9999, spec.year, false, false, err) &&
           parse_field(month, 1, 12, spec.month, false, false, err) &&
           parse_field(day, 1, 31, spec.day, false, true, err);
}

bool parse_time(const std::string &text, CalSpec &spec, std::string &err)
{
    std::vector<std::string> parts = split(text, ':');

    if (parts.size() < 2 || parts.size() > 3) {
        err = "bad time in OnCalendar: " + text;
        return false;
    }
    if (!parse_field(parts[0], 0, 23, spec.hour, false, false, err) ||
        !parse_field(parts[1], 0, 59, spec.minute, false, false, err)) {
        return false;
    }
    if (parts.size() == 3) {
        if (!parse_field(parts[2], 0, 59, spec.second, false, false, err)) {
            return false;
        }
    } else {
        spec.second.ranges.push_back({0, 0});
        spec.second.steps.push_back(1);
        spec.second.any = false;
    }
    return true;
}

bool parse_weekday_token(const std::string &token, CalSpec &spec, std::string &err)
{
    return parse_field(token, 0, 6, spec.weekday, true, false, err);
}

bool parse_calendar(const std::string &input, CalSpec &spec, std::string &err)
{
    std::string text = input;

    // Aliases are the canonical grammar with a fixed date/time.
    if (text == "minutely") {
        text = "*-*-* *:*:00";
    } else if (text == "hourly") {
        text = "*-*-* *:00:00";
    } else if (text == "daily" || text == "midnight") {
        text = "*-*-* 00:00:00";
    } else if (text == "weekly") {
        text = "Mon *-*-* 00:00:00";
    } else if (text == "monthly") {
        text = "*-*-01 00:00:00";
    } else if (text == "yearly" || text == "annually") {
        text = "*-01-01 00:00:00";
    }
    size_t i = 0;

    while (i < text.size() && text[i] == ' ') {
        i++;
    }
    if (i < text.size() && std::isalpha(static_cast<unsigned char>(text[i]))) {
        size_t end = text.find(' ', i);
        std::string token = text.substr(i, end == std::string::npos ? std::string::npos : end - i);

        if (!parse_weekday_token(token, spec, err)) {
            return false;
        }
        i = (end == std::string::npos) ? text.size() : end + 1;
        while (i < text.size() && text[i] == ' ') {
            i++;
        }
    }
    if (i < text.size()) {
        size_t end = text.find(' ', i);
        std::string token = text.substr(i, end == std::string::npos ? std::string::npos : end - i);

        if (token.find('-') != std::string::npos) {
            if (!parse_date(token, spec, err)) {
                return false;
            }
            i = (end == std::string::npos) ? text.size() : end + 1;
            while (i < text.size() && text[i] == ' ') {
                i++;
            }
        }
    }
    if (i < text.size()) {
        std::string token = text.substr(i);

        if (token.find(':') == std::string::npos) {
            err = "OnCalendar needs a time: " + input;
            return false;
        }
        if (!parse_time(token, spec, err)) {
            return false;
        }
    } else {
        // Date or weekday alone means midnight.
        spec.hour.ranges.push_back({0, 0});
        spec.hour.steps.push_back(1);
        spec.minute.ranges.push_back({0, 0});
        spec.minute.steps.push_back(1);
        spec.second.ranges.push_back({0, 0});
        spec.second.steps.push_back(1);
    }
    // Omitted fields are wildcards.
    if (spec.weekday.ranges.empty() && !spec.weekday.any) {
        spec.weekday.any = true;
    }
    if (spec.year.ranges.empty() && !spec.year.any) {
        spec.year.any = true;
    }
    if (spec.month.ranges.empty() && !spec.month.any) {
        spec.month.any = true;
    }
    if (spec.day.ranges.empty() && !spec.day.any && !spec.day.last) {
        spec.day.any = true;
    }
    bool possible = false;
    static const int k_month_days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};

    /* A day number is not enough: 2025-02-29 passes a generic month table but
     * can never occur.  Check the selected years and apply the real leap-year
     * rule, so a fixed non-leap date is rejected at load time instead of
     * silently producing no next occurrence. */
    for (int year = 1; year <= 9999 && !possible; year++) {
        if (!spec.year.matches(year)) {
            continue;
        }
        bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;

        for (int month = 1; month <= 12 && !possible; month++) {
            if (!spec.month.matches(month)) {
                continue;
            }
            int limit = k_month_days[month - 1];

            if (month == 2 && leap) {
                limit = 29;
            }
            for (int day = 1; day <= limit; day++) {
                if (spec.day.matches(day)) {
                    possible = true;
                    break;
                }
            }
            if (spec.day.last) {
                possible = true;
            }
        }
    }
    if (!possible) {
        err = "OnCalendar date never occurs: " + input;
        return false;
    }
    return true;
}

bool is_last_day(const struct tm &tm)
{
    struct tm probe = tm;

    probe.tm_mday = 1;
    probe.tm_mon++;
    if (probe.tm_mon > 11) {
        probe.tm_mon = 0;
        probe.tm_year++;
    }
    probe.tm_hour = 12;
    probe.tm_min = 0;
    probe.tm_sec = 0;
    time_t first_next = mktime(&probe);

    if (first_next < 0) {
        return false;
    }
    probe.tm_mday = 0;  // normalizes to the last day of the previous month
    time_t last = mktime(&probe);

    if (last < 0) {
        return false;
    }
    struct tm last_tm {};

    localtime_r(&last, &last_tm);
    return last_tm.tm_mday == tm.tm_mday && last_tm.tm_mon == tm.tm_mon;
}

time_t calendar_next(const CalSpec &spec, time_t base)
{
    struct tm start {};

    if (localtime_r(&base, &start) == nullptr) {
        return -1;
    }
    std::vector<int> hours;
    std::vector<int> minutes;
    std::vector<int> seconds;

    for (int v = 0; v <= 23; v++) {
        if (spec.hour.matches(v)) {
            hours.push_back(v);
        }
    }
    for (int v = 0; v <= 59; v++) {
        if (spec.minute.matches(v)) {
            minutes.push_back(v);
        }
    }
    for (int v = 0; v <= 59; v++) {
        if (spec.second.matches(v)) {
            seconds.push_back(v);
        }
    }
    if (hours.empty() || minutes.empty() || seconds.empty()) {
        return -1;
    }
    int start_year = start.tm_year + 1900;
    int max_year = spec.year.any ? start_year + 400 : spec.year.max_value();

    if (max_year > 9999) {
        max_year = 9999;
    }
    int base_hour = start.tm_hour;
    int base_minute = start.tm_min;
    int base_second = start.tm_sec;

    for (int day_offset = 0; day_offset <= 366 * 10000; day_offset++) {
        struct tm date = start;

        // Normalize the date at noon to avoid DST midnight jumps.
        date.tm_hour = 12;
        date.tm_min = 0;
        date.tm_sec = 0;
        date.tm_mday += day_offset;
        date.tm_isdst = -1;
        time_t noon = mktime(&date);

        if (noon < 0) {
            return -1;
        }
        struct tm day {};
        localtime_r(&noon, &day);
        if (day.tm_year + 1900 > max_year) {
            return -1;
        }
        if (!spec.weekday.matches(day.tm_wday)) {
            continue;
        }
        if (!spec.month.matches(day.tm_mon + 1)) {
            continue;
        }
        if (!spec.day.matches(day.tm_mday) && !(spec.day.last && is_last_day(day))) {
            continue;
        }
        if (!spec.year.matches(day.tm_year + 1900)) {
            continue;
        }
        /* Start at the first candidate that can be later than base instead
         * of walking every second of the current day.  Future days begin at
         * the first allowed value of each field. */
        for (int h : hours) {
            if (day_offset == 0 && h < base_hour) {
                continue;
            }
            bool same_hour = day_offset == 0 && h == base_hour;

            for (int m : minutes) {
                if (same_hour && m < base_minute) {
                    continue;
                }
                bool same_minute = same_hour && m == base_minute;

                for (int s : seconds) {
                    if (same_minute && s <= base_second) {
                        continue;
                    }
                    struct tm cand = day;

                    cand.tm_hour = h;
                    cand.tm_min = m;
                    cand.tm_sec = s;
                    cand.tm_isdst = -1;
                    time_t t = mktime(&cand);

                    if (t > base) {
                        return t;
                    }
                }
            }
        }
    }
    return -1;
}

}  // namespace

bool timer_calendar_valid(const std::string &spec, std::string &err)
{
    CalSpec cs;

    return parse_calendar(spec, cs, err);
}

bool timer_calendar_next(const std::string &spec, time_t base, time_t &out,
                         std::string &err)
{
    CalSpec cs;

    if (!parse_calendar(spec, cs, err)) {
        return false;
    }
    time_t next = calendar_next(cs, base);

    if (next < 0) {
        err = "OnCalendar has no future occurrence: " + spec;
        return false;
    }
    out = next;
    return true;
}

}  // namespace faro
