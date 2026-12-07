// Faro test suite — OnCalendar parser and next-occurrence tests.
// SPDX-License-Identifier: MIT
#include "manager/timer.hpp"

#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <string>

namespace {

int failures = 0;

#define CHECK(expr) do { \
    if (!(expr)) { \
        std::fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #expr); \
        failures++; \
    } \
} while (0)

void test_valid_and_invalid_expressions()
{
    std::string err;

    CHECK(faro::timer_calendar_valid("daily", err));
    CHECK(faro::timer_calendar_valid("Mon *-*-* 12:30:00", err));
    CHECK(faro::timer_calendar_valid("*-*-01 00:00:00", err));
    CHECK(!faro::timer_calendar_valid("*-13-01 00:00:00", err));
    CHECK(faro::timer_calendar_valid("*-*-last,1 00:00:00", err));
    CHECK(faro::timer_calendar_valid("2024-02-29 00:00:00", err));
    CHECK(!faro::timer_calendar_valid("2025-02-29 00:00:00", err));
    CHECK(faro::timer_calendar_valid("*-02-29 00:00:00", err));
    CHECK(!faro::timer_calendar_valid("Monx *-*-* 12:30:00", err));
    CHECK(!faro::timer_calendar_valid("*-*-* last:00:00", err));
    CHECK(!err.empty());
}

void test_next_occurrence_is_strictly_future()
{
    (void)setenv("TZ", "UTC", 1);
    tzset();

    struct tm base_tm {};
    base_tm.tm_year = 124;  // 2024
    base_tm.tm_mon = 0;
    base_tm.tm_mday = 1;
    base_tm.tm_hour = 0;
    base_tm.tm_min = 0;
    base_tm.tm_sec = 0;
    base_tm.tm_isdst = -1;
    const time_t base = mktime(&base_tm);

    time_t next = 0;
    std::string err;
    CHECK(faro::timer_calendar_next("daily", base, next, err));
    CHECK(next > base);

    struct tm next_tm {};
    CHECK(localtime_r(&next, &next_tm) != nullptr);
    CHECK(next_tm.tm_year == 124);
    CHECK(next_tm.tm_mon == 0);
    CHECK(next_tm.tm_mday == 2);
    CHECK(next_tm.tm_hour == 0);
    CHECK(next_tm.tm_min == 0);
    CHECK(next_tm.tm_sec == 0);
}

void test_far_future_and_minutely()
{
    (void)setenv("TZ", "UTC", 1);
    tzset();

    struct tm base_tm {};
    base_tm.tm_year = 124;  // 2024
    base_tm.tm_mon = 0;
    base_tm.tm_mday = 1;
    base_tm.tm_hour = 0;
    base_tm.tm_min = 0;
    base_tm.tm_sec = 30;
    base_tm.tm_isdst = -1;
    const time_t base = mktime(&base_tm);
    time_t next = 0;
    std::string err;

    CHECK(faro::timer_calendar_next("2035-*-01 00:00:00", base, next, err));
    struct tm next_tm {};
    CHECK(localtime_r(&next, &next_tm) != nullptr);
    CHECK(next_tm.tm_year == 135);
    CHECK(next_tm.tm_mon == 0);
    CHECK(next_tm.tm_mday == 1);

    CHECK(faro::timer_calendar_next("minutely", base, next, err));
    CHECK(localtime_r(&next, &next_tm) != nullptr);
    CHECK(next_tm.tm_year == 124);
    CHECK(next_tm.tm_mon == 0);
    CHECK(next_tm.tm_mday == 1);
    CHECK(next_tm.tm_hour == 0);
    CHECK(next_tm.tm_min == 1);
    CHECK(next_tm.tm_sec == 0);
}

}  // namespace

int main()
{
    test_valid_and_invalid_expressions();
    test_next_occurrence_is_strictly_future();
    test_far_future_and_minutely();
    if (failures != 0) {
        std::fprintf(stderr, "timer calendar tests: %d failure(s)\n", failures);
        return 1;
    }
    std::puts("timer calendar tests: PASS");
    return 0;
}
