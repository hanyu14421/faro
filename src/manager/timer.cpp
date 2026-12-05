// Faro — timer units: monotonic triggers plus a small OnCalendar subset.
// SPDX-License-Identifier: MIT
#include "manager/manager_internal.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <string>

#include "manager/manager.hpp"
#include "manager/timer.hpp"

namespace faro {
namespace {

int64_t seconds_to_ns(double sec)
{
    return static_cast<int64_t>(sec * 1000000000.0);
}

}  // namespace

// Computes the next fire time for the union of triggers. Returns 0 when no
// future trigger exists, -1 on a bad calendar expression.
static int64_t timer_next_ns(const TimerSpec &spec, uint64_t now_ns, uint64_t boot_ns,
                      uint64_t last_ns, std::string &err)
{
    bool have = false;
    int64_t best = 0;
    auto consider = [&](int64_t when) {
        if (when > static_cast<int64_t>(now_ns) && (!have || when < best)) {
            best = when;
            have = true;
        }
    };

    int64_t now_sec = static_cast<int64_t>(now_ns / 1000000000ull);

    if (last_ns == 0 && spec.on_boot_sec >= 0) {
        consider(static_cast<int64_t>(boot_ns) + seconds_to_ns(spec.on_boot_sec));
    }
    if (last_ns == 0 && spec.on_active_sec >= 0) {
        consider(static_cast<int64_t>(now_ns) + seconds_to_ns(spec.on_active_sec));
    }
    if (spec.on_unit_inactive_sec >= 0) {
        consider(static_cast<int64_t>(now_ns) + seconds_to_ns(spec.on_unit_inactive_sec));
    }
    time_t base = now_sec;

    if (last_ns != 0 && static_cast<int64_t>(last_ns / 1000000000ull) > base) {
        base = static_cast<time_t>(last_ns / 1000000000ull);
    }
    for (const std::string &cal : spec.on_calendar) {
        time_t next = 0;

        if (!timer_calendar_next(cal, base, next, err)) {
            return -1;
        }
        consider(static_cast<int64_t>(next * 1000000000ll));
    }
    return have ? best : 0;
}

namespace detail {

void timer_unit_cb(void *user)
{
    detail::TimerTag *t = static_cast<detail::TimerTag *>(user);

    t->mgr->handle_timer_unit(t->idx);
    delete t;
}

}  // namespace detail

int Manager::start_timer(int idx)
{
    Unit &u = units_[idx];

    u.svc.state = FARO_STARTED;
    u.svc.target = FARO_STARTED;
    u.svc.generation++;
    u.svc.failed = 0;
    u.timer_last_ns = 0;
    arm_timer(idx);
    return 0;
}

void Manager::stop_timer(int idx)
{
    Unit &u = units_[idx];

    u.svc.target = FARO_STOPPED;
    if (u.timer_id >= 0) {
        detail::TimerTag *tag =
            static_cast<detail::TimerTag *>(faro_loop_cancel_timer(loop_, u.timer_id));

        delete tag;
        u.timer_id = -1;
    }
    u.svc.state = FARO_STOPPED;
    u.svc.pid = 0;
}

void Manager::arm_timer(int idx)
{
    Unit &u = units_[idx];

    if (shutting_down_ || u.svc.target == FARO_STOPPED) {
        return;
    }
    std::string err;
    int64_t next = timer_next_ns(u.file.timer, faro_now_ns(), boot_ns_, u.timer_last_ns, err);

    if (next < 0) {
        note("ERR", "timer " + u.file.name + ": " + err);
        return;
    }
    if (next == 0) {
        return;
    }
    detail::TimerTag *tag = new detail::TimerTag{this, idx, false};

    u.timer_id = faro_loop_add_timer(loop_, static_cast<uint64_t>(next),
                                     detail::timer_unit_cb, tag);
    if (u.timer_id < 0) {
        delete tag;
        note("ERR", "timer " + u.file.name + ": no free timer slot");
    }
}

}  // namespace faro
