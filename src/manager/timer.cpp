// Faro — timer units: monotonic triggers, OnCalendar, accuracy and randomness.
// SPDX-License-Identifier: MIT
#include "manager/manager_internal.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <climits>
#include <fcntl.h>
#include <sys/file.h>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "manager/manager.hpp"
#include "manager/timer.hpp"

namespace faro {
namespace {

constexpr int64_t kNsPerSec = 1000000000;

int64_t seconds_to_ns(double sec)
{
    return static_cast<int64_t>(sec * static_cast<double>(kNsPerSec));
}

int64_t add_ns_saturating(int64_t base, int64_t add)
{
    if (add <= 0) {
        return base;
    }
    if (base > INT64_MAX - add) {
        return INT64_MAX;
    }
    return base + add;
}

time_t wall_seconds()
{
    struct timespec ts {};

    (void)clock_gettime(CLOCK_REALTIME, &ts);
    return ts.tv_sec;
}

// SplitMix64: enough for scheduling jitter, no dependency on <random>.
uint64_t splitmix64()
{
    static uint64_t state = 0;

    if (state == 0) {
        struct timespec ts {};

        (void)clock_gettime(CLOCK_REALTIME, &ts);
        state = static_cast<uint64_t>(ts.tv_nsec) ^
                (static_cast<uint64_t>(ts.tv_sec) << 20) ^
                (static_cast<uint64_t>(getpid()) << 40) ^ 0x9e3779b97f4a7c15ull;
    }
    state += 0x9e3779b97f4a7c15ull;
    uint64_t z = state;

    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

struct NextFire {
    bool has = false;
    int64_t mono = 0;  // nominal monotonic onset
    time_t wall = 0;   // nominal wall-clock onset (for calendar bookkeeping)
};

NextFire next_fire(const TimerSpec &spec, uint64_t mono_now, uint64_t boot_ns,
                   uint64_t started_ns, uint64_t last_mono, time_t last_wall,
                   bool active_ok, uint64_t active_since, bool inactive_ok,
                   uint64_t inactive_since, std::string &err)
{
    NextFire best;
    auto consider = [&](int64_t mono, time_t wall, bool allow_elapsed) {
        if (mono <= static_cast<int64_t>(mono_now)) {
            /* A one-shot deadline that elapsed before it could be armed (for
             * example OnBootSec=0) fires immediately.  OnUnitActiveSec and
             * OnUnitInactiveSec are consumed once they fire, so an elapsed
             * deadline there must stay dropped instead of firing every tick. */
            if (!allow_elapsed) {
                return;
            }
            mono = static_cast<int64_t>(mono_now) + 1;
        }
        if (!best.has || mono < best.mono) {
            best.has = true;
            best.mono = mono;
            best.wall = wall;
        }
    };
    time_t wall_now = wall_seconds();

    if (last_mono == 0 && spec.on_startup_sec >= 0) {
        int64_t offset = seconds_to_ns(spec.on_startup_sec);

        consider(static_cast<int64_t>(boot_ns) + offset,
                 wall_now + static_cast<time_t>(spec.on_startup_sec), true);
    }
    if (last_mono == 0 && spec.on_boot_sec >= 0) {
        int64_t offset = seconds_to_ns(spec.on_boot_sec);

        consider(static_cast<int64_t>(boot_ns) + offset,
                 wall_now + static_cast<time_t>(spec.on_boot_sec), true);
    }
    if (last_mono == 0 && spec.on_active_sec >= 0) {
        int64_t offset = seconds_to_ns(spec.on_active_sec);
        /* OnActiveSec is measured from when the Timer Unit itself was
         * started, not from the latest reload/rearm. */
        uint64_t base = started_ns != 0 ? started_ns : mono_now;

        consider(static_cast<int64_t>(base) + offset,
                 wall_now + static_cast<time_t>(spec.on_active_sec), true);
    }
    if (active_ok && spec.on_unit_active_sec >= 0 && active_since != 0) {
        int64_t offset = seconds_to_ns(spec.on_unit_active_sec);

        consider(static_cast<int64_t>(active_since) + offset,
                 wall_now + static_cast<time_t>(spec.on_unit_active_sec),
                 last_mono == 0);
    }
    if (inactive_ok && spec.on_unit_inactive_sec >= 0 && inactive_since != 0) {
        int64_t offset = seconds_to_ns(spec.on_unit_inactive_sec);

        consider(static_cast<int64_t>(inactive_since) + offset,
                 wall_now + static_cast<time_t>(spec.on_unit_inactive_sec),
                 last_mono == 0);
    }
    time_t base_wall = wall_now;

    if (last_wall > base_wall) {
        base_wall = last_wall;
    }
    for (const std::string &cal : spec.on_calendar) {
        time_t next = 0;

        if (!timer_calendar_next(cal, base_wall, next, err)) {
            return NextFire{};
        }
        if (next > base_wall) {
            time_t seconds = next - wall_now;

            if (seconds > INT64_MAX / kNsPerSec) {
                continue;
            }
            int64_t delta = seconds * kNsPerSec;

            if (static_cast<int64_t>(mono_now) > INT64_MAX - delta) {
                continue;
            }
            consider(static_cast<int64_t>(mono_now) + delta, next, false);
        }
    }
    return best;
}

bool ensure_dir(const std::string &path)
{
    if (path.empty()) {
        return false;
    }
    std::string cur;

    for (size_t i = 0; i < path.size(); i++) {
        cur.push_back(path[i]);
        if (path[i] == '/' && i > 0) {
            (void)mkdir(cur.c_str(), 0755);
        }
    }
    if (mkdir(path.c_str(), 0755) == 0) {
        return true;
    }
    if (errno != EEXIST) {
        return false;
    }
    struct stat st {};

    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

std::string state_path(const std::string &state_dir, const std::string &key)
{
    return state_dir + "/timers/" + key;
}

bool read_last_wall(const std::string &path, time_t &out)
{
    FILE *f = fopen(path.c_str(), "re");

    if (f == nullptr) {
        return false;
    }
    char buf[64];
    bool got = fgets(buf, sizeof(buf), f) != nullptr;
    bool closed = fclose(f) == 0;

    if (!got || !closed) {
        return false;
    }
    errno = 0;
    char *end = nullptr;
    long long v = std::strtoll(buf, &end, 10);

    if (errno != 0 || end == buf || v <= 0) {
        return false;
    }
    while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n') {
        end++;
    }
    if (*end != '\0') {
        return false;
    }
    out = static_cast<time_t>(v);
    return true;
}

bool write_last_wall(const std::string &path, time_t value)
{
    /* Readers never take the lock: rename() makes the replacement atomic.
     * The lock only serialises two writers (for example two managers sharing
     * a state directory during a handover) so they cannot interleave writes
     * to the same temporary file. */
    std::string lock_path = path + ".lock";
    int lock_fd = open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);

    if (lock_fd < 0) {
        return false;
    }
    while (flock(lock_fd, LOCK_EX) != 0) {
        if (errno != EINTR) {
            (void)close(lock_fd);
            return false;
        }
    }
    std::string tmp = path + ".tmp." + std::to_string(static_cast<long long>(getpid()));
    bool ok = true;
    int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);

    if (fd < 0) {
        ok = false;
    } else {
        std::string line = std::to_string(static_cast<long long>(value)) + "\n";
        size_t written = 0;

        while (written < line.size()) {
            ssize_t n = write(fd, line.data() + written, line.size() - written);

            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0) {
                ok = false;
                break;
            }
            written += static_cast<size_t>(n);
        }
        /* The temporary file must be durable before rename; otherwise a
         * power loss can leave the new name pointing at unwritten data. */
        if (ok && fsync(fd) != 0) {
            ok = false;
        }
        if (close(fd) != 0) {
            ok = false;
        }
    }
    if (ok && rename(tmp.c_str(), path.c_str()) != 0) {
        ok = false;
    }
    if (!ok) {
        (void)unlink(tmp.c_str());
    } else {
        /* rename is atomic in the namespace, but the directory entry itself
         * also needs fsync so the new state survives a crash. */
        size_t slash = path.rfind('/');
        std::string dir = slash == std::string::npos ? "." : path.substr(0, slash);
        int dir_fd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);

        if (dir_fd < 0 || fsync(dir_fd) != 0) {
            ok = false;
        }
        if (dir_fd >= 0) {
            (void)close(dir_fd);
        }
        /* A failed directory fsync does not invalidate the rename: the new
         * file is already visible and is strictly newer than the old one.
         * Keep it and report failure, rather than deleting the only state. */
    }
    (void)flock(lock_fd, LOCK_UN);
    (void)close(lock_fd);
    return ok;
}

// Earliest OnCalendar occurrence that is later than `last` and not later than
// `now`. Returns false when nothing was missed.
bool missed_calendar(const TimerSpec &spec, time_t last, time_t now, time_t &found)
{
    bool any = false;

    for (const std::string &cal : spec.on_calendar) {
        time_t cand = 0;
        std::string err;

        /* Persistent timers need the earliest occurrence missed since the
         * saved wall time, not every occurrence in between.  Asking for the
         * first one also removes the old 2048-occurrence cutoff. */
        if (!timer_calendar_next(cal, last, cand, err) || cand > now) {
            continue;
        }
        found = any ? std::min(found, cand) : cand;
        any = true;
    }
    return any;
}

}  // namespace

namespace detail {

void timer_unit_cb(void *user)
{
    detail::TimerTag *t = static_cast<detail::TimerTag *>(user);

    int idx = t->mgr->index_of_id(t->unit_id);
    if (idx >= 0) {
        t->mgr->handle_timer_unit(idx);
    }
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
    u.timer_started_ns = faro_now_ns();
    u.timer_last_wall = 0;
    u.timer_active_since_ns = 0;
    u.timer_inactive_since_ns = 0;
    u.timer_target_was_active = false;
    const TimerSpec &spec = u.file.timer;
    int target_idx = index_of(spec.unit);

    if (target_idx >= 0 &&
        units_[static_cast<size_t>(target_idx)].svc.state != FARO_STOPPED) {
        u.timer_active_since_ns = faro_now_ns();
        u.timer_target_was_active = true;
    }

    // Persistent OnCalendar timers catch up once if an occurrence was missed
    // while the manager was not running.
    if (spec.persistent && !spec.on_calendar.empty()) {
        std::string dir = state_dir_ + "/timers";
        std::string path = state_path(state_dir_, u.key);
        time_t last = 0;

        if (ensure_dir(dir) && read_last_wall(path, last)) {
            time_t now = wall_seconds();
            time_t missed = 0;

            u.timer_last_wall = last;
            if (missed_calendar(spec, last, now, missed)) {
                int t = index_of(spec.unit);

                if (t >= 0) {
                    /* The missed occurrence is consumed even when the target
                     * is already active; otherwise a later manager restart
                     * would compensate the same event again. */
                    u.timer_last_wall = now;
                    if (!write_last_wall(path, now)) {
                        note("WARN", "timer " + u.file.name +
                                         ": cannot write timer state");
                    }
                    if (units_[static_cast<size_t>(t)].svc.state == FARO_STOPPED) {
                        units_[static_cast<size_t>(t)].svc.target = FARO_STARTED;
                        units_[static_cast<size_t>(t)].svc.failed = 0;
                    }
                }
            }
        }
    }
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
    release_dependencies(idx);
}

void Manager::advance_timers()
{
    for (size_t i = 0; i < units_.size(); i++) {
        Unit &u = units_[i];

        if (u.file.kind != UnitKind::Timer || u.svc.state != FARO_STARTED) {
            continue;
        }
        int t = index_of(u.file.timer.unit);

        if (t < 0) {
            continue;
        }
        const faro_service &target = units_[static_cast<size_t>(t)].svc;

        if (target.state != FARO_STOPPED) {
            u.timer_inactive_since_ns = 0;
            if (!u.timer_target_was_active) {
                /* Inactive -> active is a new activation baseline.  An
                 * OnUnitActiveSec deadline computed from the previous
                 * activation is stale and must be replaced now, even when a
                 * calendar timer currently occupies the slot. */
                u.timer_target_was_active = true;
                u.timer_active_since_ns = faro_now_ns();
                if (u.file.timer.on_unit_active_sec >= 0) {
                    arm_timer(static_cast<int>(i));
                }
            } else if (u.timer_active_since_ns == 0) {
                u.timer_active_since_ns = faro_now_ns();
            }
        } else {
            u.timer_active_since_ns = 0;
            if (u.timer_target_was_active) {
                /* Active -> inactive starts the OnUnitInactiveSec clock.
                 * Keep the old flag set until arm_timer() has read the
                 * freshly recorded inactive timestamp. */
                u.timer_inactive_since_ns = faro_now_ns();
                if (u.file.timer.on_unit_inactive_sec >= 0) {
                    arm_timer(static_cast<int>(i));
                }
                u.timer_target_was_active = false;
            }
        }
        /* A timer that lost the allocation race must not miss OnBoot/OnStartup
         * forever; retry on the next tick once a slot is available. */
        if (u.timer_arm_failed && u.timer_id < 0) {
            arm_timer(static_cast<int>(i));
        }
    }
}

void Manager::write_timer_state(int idx)
{
    Unit &u = units_[idx];

    if (!u.file.timer.persistent || u.file.timer.on_calendar.empty() || u.timer_last_wall == 0) {
        return;
    }
    std::string dir = state_dir_ + "/timers";

    if (!ensure_dir(dir)) {
        note("WARN", "timer " + u.file.name + ": cannot create " + dir + "; persistence skipped");
        return;
    }
    if (!write_last_wall(state_path(state_dir_, u.key), u.timer_last_wall)) {
        note("WARN", "timer " + u.file.name + ": cannot write timer state");
    }
}

void Manager::handle_timer_unit(int idx)
{
    if (idx < 0 || idx >= static_cast<int>(units_.size())) {
        return;
    }
    Unit &u = units_[idx];

    u.timer_id = -1;
    if (shutting_down_ || u.svc.target == FARO_STOPPED) {
        return;
    }
    time_t wall = wall_seconds();

    u.timer_last_ns = faro_now_ns();
    // Keep the nominal onset: with AccuracySec the callback may run early.
    u.timer_last_wall = (u.timer_next_wall > u.timer_last_wall) ? u.timer_next_wall : wall;
    u.timer_next_wall = 0;
    u.timer_next_ns = 0;

    int t = index_of(u.file.timer.unit);
    bool target_active_now =
        t >= 0 && units_[static_cast<size_t>(t)].svc.state != FARO_STOPPED;

    if (!target_active_now) {
        // systemd semantics: OnUnitActiveSec is relative to the last activation,
        // so a target that stays active does not make the timer repeat.
        u.timer_active_since_ns = 0;
    }
    if (t < 0) {
        note("ERR", "timer " + u.file.name + ": target unit not loaded: " + u.file.timer.unit);
    } else if (units_[static_cast<size_t>(t)].svc.state == FARO_STOPPED) {
        units_[static_cast<size_t>(t)].svc.target = FARO_STARTED;
        units_[static_cast<size_t>(t)].svc.failed = 0;
        // advance() runs on the manager tick, never from inside a callback.
    }
    write_timer_state(idx);

    std::string err;
    NextFire nf = next_fire(u.file.timer, faro_now_ns(), boot_ns_, u.timer_started_ns,
                            u.timer_last_ns, u.timer_last_wall, false, 0, false, 0,
                            err);

    if (!err.empty()) {
        note("ERR", "timer " + u.file.name + ": " + err);
        u.svc.failed = 1;
        stop_timer(idx);
        return;
    }
    if (!nf.has && !u.file.timer.remain_after_elapse) {
        stop_timer(idx);
        return;
    }
    arm_timer(idx);
}

void Manager::arm_timer(int idx)
{
    Unit &u = units_[idx];

    if (shutting_down_ || u.svc.target == FARO_STOPPED) {
        return;
    }
    /* Every arm replaces the schedule.  Cancel first so a rearm on an
     * activation transition cannot leak the old timer slot/tag. */
    if (u.timer_id >= 0) {
        detail::TimerTag *old =
            static_cast<detail::TimerTag *>(faro_loop_cancel_timer(loop_, u.timer_id));

        delete old;
        u.timer_id = -1;
    }
    u.timer_arm_failed = false;
    int t = index_of(u.file.timer.unit);
    bool target_active = false;
    uint64_t inactive_since = 0;

    if (t >= 0) {
        target_active = units_[static_cast<size_t>(t)].svc.state != FARO_STOPPED;
    }
    if (!target_active) {
        /* This timestamp is reset as soon as the target becomes active, so
         * it is still the correct base even after the transition flag has
         * been cleared (for example when a retry arms after a slot miss). */
        inactive_since = u.timer_inactive_since_ns;
    }
    std::string err;
    NextFire nf = next_fire(u.file.timer, faro_now_ns(), boot_ns_, u.timer_started_ns,
                            u.timer_last_ns, u.timer_last_wall, target_active,
                            u.timer_active_since_ns, !target_active, inactive_since,
                            err);

    if (!err.empty()) {
        note("ERR", "timer " + u.file.name + ": " + err);
        u.svc.failed = 1;
        stop_timer(idx);
        return;
    }
    if (!nf.has) {
        u.timer_next_ns = 0;
        u.timer_next_wall = 0;
        if (!u.file.timer.remain_after_elapse) {
            stop_timer(idx);
        }
        return;
    }
    uint64_t now = faro_now_ns();
    int64_t deadline = nf.mono;
    const TimerSpec &spec = u.file.timer;

    if (spec.accuracy_sec > 0) {
        /* systemd semantics: never before the nominal time; the timer may
         * be delayed by up to AccuracySec (default one minute there). */
        deadline = add_ns_saturating(deadline, seconds_to_ns(spec.accuracy_sec));
    }
    if (spec.randomized_sec > 0) {
        int64_t span_ns = seconds_to_ns(spec.randomized_sec);

        if (span_ns > 0) {
            deadline = add_ns_saturating(
                deadline, static_cast<int64_t>(splitmix64() % static_cast<uint64_t>(span_ns)));
        }
    }
    int64_t floor_ns = static_cast<int64_t>(now) + 1000000;

    if (deadline < floor_ns) {
        deadline = floor_ns;
    }
    u.timer_next_ns = nf.mono > 0 ? static_cast<uint64_t>(nf.mono) : 0;
    u.timer_next_wall = nf.wall;
    detail::TimerTag *tag = new detail::TimerTag{this, u.id, false};

    u.timer_id = faro_loop_add_timer(loop_, static_cast<uint64_t>(deadline),
                                     detail::timer_unit_cb, tag);
    if (u.timer_id < 0) {
        delete tag;
        u.timer_arm_failed = true;
        note("ERR", "timer " + u.file.name + ": no free timer slot");
    }
}

}  // namespace faro
