// Faro — OnCalendar subset (no Manager dependencies: shared with faro-check).
// Supported: minutely, hourly, daily/midnight, weekly, monthly, yearly,
// "HH:MM", "HH:MM:SS", "*-*-* HH:MM[:SS]".
// SPDX-License-Identifier: MIT
#include "manager/timer.hpp"

namespace faro {
namespace {

enum class CalKind { Minutely, Hourly, Daily, Weekly, Monthly, Yearly };

struct CalSpec {
    CalKind kind = CalKind::Daily;
    int hour = 0;
    int minute = 0;
    int second = 0;
};

bool parse_int_field(const std::string &s, int lo, int hi, int &out)
{
    if (s.empty() || s.size() > 2) {
        return false;
    }
    int v = 0;

    for (char c : s) {
        if (c < '0' || c > '9') {
            return false;
        }
        v = v * 10 + (c - '0');
    }
    if (v < lo || v > hi) {
        return false;
    }
    out = v;
    return true;
}

bool parse_calendar(const std::string &text, CalSpec &spec, std::string &err)
{
    if (text == "minutely") {
        spec.kind = CalKind::Minutely;
        return true;
    }
    if (text == "hourly") {
        spec.kind = CalKind::Hourly;
        return true;
    }
    if (text == "daily" || text == "midnight") {
        spec.kind = CalKind::Daily;
        return true;
    }
    if (text == "weekly") {
        spec.kind = CalKind::Weekly;
        return true;
    }
    if (text == "monthly") {
        spec.kind = CalKind::Monthly;
        return true;
    }
    if (text == "yearly" || text == "annually") {
        spec.kind = CalKind::Yearly;
        return true;
    }
    std::string t = text;

    if (t.compare(0, 6, "*-*-* ") == 0) {
        t = t.substr(6);
    }
    if (t.size() > 8 || t.size() < 4 || t.find(':') == std::string::npos) {
        err = "unsupported OnCalendar: " + text +
              " (supported: minutely/hourly/daily/weekly/monthly/yearly, HH:MM[:SS])";
        return false;
    }
    size_t c1 = t.find(':');

    if (!parse_int_field(t.substr(0, c1), 0, 23, spec.hour)) {
        err = "bad hour in OnCalendar: " + text;
        return false;
    }
    size_t c2 = t.find(':', c1 + 1);
    std::string mm = t.substr(c1 + 1, (c2 == std::string::npos) ? std::string::npos : c2 - c1 - 1);

    if (!parse_int_field(mm, 0, 59, spec.minute)) {
        err = "bad minute in OnCalendar: " + text;
        return false;
    }
    if (c2 != std::string::npos && !parse_int_field(t.substr(c2 + 1), 0, 59, spec.second)) {
        err = "bad second in OnCalendar: " + text;
        return false;
    }
    spec.kind = CalKind::Daily;
    return true;
}

time_t calendar_next(const CalSpec &spec, time_t now)
{
    struct tm tm {};
    localtime_r(&now, &tm);
    tm.tm_isdst = -1;

    switch (spec.kind) {
    case CalKind::Minutely:
        return (now / 60 + 1) * 60;
    case CalKind::Hourly:
        tm.tm_min = 0;
        tm.tm_sec = 0;
        if (mktime(&tm) <= now) {
            tm.tm_hour++;
        }
        return mktime(&tm);
    case CalKind::Weekly:
        tm.tm_hour = 0;
        tm.tm_min = 0;
        tm.tm_sec = 0;
        {
            int delta = (1 - tm.tm_wday + 7) % 7;

            tm.tm_mday += (delta == 0) ? 7 : delta;
        }
        return mktime(&tm);
    case CalKind::Monthly:
        tm.tm_mday = 1;
        tm.tm_mon++;
        tm.tm_hour = 0;
        tm.tm_min = 0;
        tm.tm_sec = 0;
        return mktime(&tm);
    case CalKind::Yearly:
        tm.tm_mon = 0;
        tm.tm_mday = 1;
        tm.tm_hour = 0;
        tm.tm_min = 0;
        tm.tm_sec = 0;
        tm.tm_year++;
        return mktime(&tm);
    case CalKind::Daily:
        tm.tm_hour = spec.hour;
        tm.tm_min = spec.minute;
        tm.tm_sec = spec.second;
        if (mktime(&tm) <= now) {
            tm.tm_mday++;
        }
        return mktime(&tm);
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
        err = "OnCalendar out of range: " + spec;
        return false;
    }
    out = next;
    return true;
}

}  // namespace faro
