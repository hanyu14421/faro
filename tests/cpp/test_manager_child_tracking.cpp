/* Faro test suite — manager child identity across reload.
 * SPDX-License-Identifier: MIT
 */
#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include "faro/loop.h"
#include "manager/control.hpp"
#include "manager/manager.hpp"
#include "manager/manager_internal.hpp"

#ifndef W_EXITCODE
#define W_EXITCODE(ret, sig) (((ret) << 8) | (sig))
#endif

#define CHECK(expr) do { \
    if (!(expr)) { \
        std::fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #expr); \
        return 1; \
    } \
} while (0)

namespace {

/* Test-only interposition for the mount helper. The flag is inherited across
 * fork, so the helper blocks before entering mount(2) while the timeout path
 * under test runs in the manager. */
static volatile int g_block_mount = 0;
static volatile int g_mount_fake_rc = -999;

extern "C" int mount(const char *source, const char *target,
                     const char *filesystemtype, unsigned long mountflags,
                     const void *data)
{
    if (g_block_mount) {
        for (;;) {
            pause();
        }
    }
    if (g_mount_fake_rc != -999) {
        return g_mount_fake_rc;
    }
    return static_cast<int>(syscall(SYS_mount, source, target, filesystemtype, mountflags, data));
}

struct TempTree {
    std::string path;

    TempTree()
    {
        char pattern[] = "/tmp/faro-child-tracking-XXXXXX";
        char *created = mkdtemp(pattern);
        if (created != nullptr) {
            path = created;
            std::filesystem::create_directories(path + "/units");
            std::filesystem::create_directories(path + "/logs");
            std::filesystem::create_directories(path + "/state");
        }
    }

    ~TempTree()
    {
        if (!path.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    }

    bool write_unit(const std::string &name, const std::string &contents)
    {
        std::ofstream out(path + "/units/" + name);
        out << contents;
        return out.good();
    }

    std::string units() const { return path + "/units"; }
    std::string logs() const { return path + "/logs"; }
    std::string state() const { return path + "/state"; }
};

struct LoopGuard {
    faro_loop loop{};
    bool initialized = false;

    LoopGuard()
    {
        initialized = faro_loop_init(&loop, nullptr, nullptr) == 0;
    }

    ~LoopGuard()
    {
        if (initialized) {
            faro_loop_fini(&loop);
        }
    }
};

struct ChildGuard {
    pid_t pid = 0;
    bool reaped = false;

    ~ChildGuard()
    {
        if (pid <= 0 || reaped) {
            return;
        }
        (void)kill(pid, SIGKILL);
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
    }

    bool terminate_and_reap(int signo, int &status)
    {
        if (pid <= 0 || reaped) {
            return false;
        }
        (void)kill(pid, signo);
        pid_t result;
        do {
            result = waitpid(pid, &status, 0);
        } while (result < 0 && errno == EINTR);
        if (result == pid) {
            reaped = true;
            return true;
        }
        return false;
    }
};


bool wait_for_comm(pid_t pid, const std::string &expected)
{
    for (int attempt = 0; attempt < 2000; attempt++) {
        std::ifstream in("/proc/" + std::to_string(pid) + "/comm");
        std::string comm;
        if (std::getline(in, comm) && comm == expected) {
            return true;
        }
        usleep(1000);
    }
    return false;
}

const char *kSleeper =
    "type = process\n"
    "command = /bin/sleep 60\n"
    "restart = no\n";

int test_live_child_survives_index_reordering()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("zeta.service", kSleeper));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));

    int old_index = manager.index_of("zeta.service");
    CHECK(old_index >= 0);
    uint64_t old_id = manager.units()[static_cast<size_t>(old_index)].id;

    CHECK(manager.start("zeta.service", err) == 0);
    const faro::Unit &started = manager.units()[static_cast<size_t>(manager.index_of("zeta.service"))];
    ChildGuard child{started.svc.pid, false};

    CHECK(child.pid > 1);
    CHECK(started.svc.state == FARO_STARTED);

    CHECK(tree.write_unit("alpha.service",
                          "type = process\n"
                          "command = /bin/true\n"
                          "restart = no\n"));
    CHECK(manager.reload(err));

    int new_index = manager.index_of("zeta.service");
    CHECK(new_index >= 0);
    CHECK(new_index != old_index);
    CHECK(manager.units()[static_cast<size_t>(new_index)].id == old_id);
    CHECK(manager.units()[static_cast<size_t>(new_index)].svc.pid == child.pid);
    CHECK(manager.units()[static_cast<size_t>(new_index)].svc.state == FARO_STARTED);

    int status = 0;
    CHECK(child.terminate_and_reap(SIGTERM, status));
    manager.handle_child(child.pid, status);

    const faro::Unit &finished = manager.units()[static_cast<size_t>(new_index)];
    CHECK(finished.id == old_id);
    CHECK(finished.svc.pid == 0);
    CHECK(finished.svc.state == FARO_STOPPED);
    CHECK(finished.svc.failed == 0);
    return 0;
}

int test_removed_live_service_is_not_replaced_by_same_name_target()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("worker.service", kSleeper));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));

    int old_index = manager.index_of("worker.service");
    CHECK(old_index >= 0);
    uint64_t old_id = manager.units()[static_cast<size_t>(old_index)].id;

    CHECK(manager.start("worker.service", err) == 0);
    const faro::Unit &started = manager.units()[static_cast<size_t>(manager.index_of("worker.service"))];
    ChildGuard child{started.svc.pid, false};

    CHECK(child.pid > 1);
    CHECK(started.svc.state == FARO_STARTED);

    std::filesystem::remove(tree.path + "/units/worker.service");
    /* Unit identity includes the suffix: worker.target is not worker.service.
     * The active service must remain tracked until its child is collected. */
    CHECK(tree.write_unit("worker.target", ""));
    CHECK(manager.reload(err));

    bool retained_service = false;
    bool loaded_target = false;
    for (const faro::Unit &unit : manager.units()) {
        if (unit.key == "worker.service" && unit.id == old_id &&
            unit.svc.pid == child.pid) {
            retained_service = true;
        }
        if (unit.key == "worker.target") {
            loaded_target = true;
        }
    }
    CHECK(loaded_target);
    CHECK(retained_service);

    int status = 0;
    CHECK(child.terminate_and_reap(SIGTERM, status));
    manager.handle_child(child.pid, status);

    int retained_index = manager.index_of("worker.service");
    CHECK(retained_index >= 0);
    const faro::Unit &finished = manager.units()[static_cast<size_t>(retained_index)];
    CHECK(finished.id == old_id);
    CHECK(finished.svc.pid == 0);
    CHECK(finished.svc.state == FARO_STOPPED);
    return 0;
}


int test_restart_waits_for_old_child_before_new_instance()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("worker.service", kSleeper));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("worker.service", err) == 0);

    int index = manager.index_of("worker.service");
    CHECK(index >= 0);
    pid_t old_pid = manager.units()[static_cast<size_t>(index)].svc.pid;
    uint64_t unit_id = manager.units()[static_cast<size_t>(index)].id;
    uint64_t old_generation = manager.units()[static_cast<size_t>(index)].svc.generation;
    CHECK(old_pid > 1);
    ChildGuard old_child{old_pid, false};
    CHECK(manager.units()[static_cast<size_t>(index)].svc.state == FARO_STARTED);

    CHECK(manager.restart_service("worker.service", err) == 0);
    index = manager.index_of("worker.service");
    CHECK(index >= 0);
    const faro::Unit &stopping = manager.units()[static_cast<size_t>(index)];
    CHECK(stopping.id == unit_id);
    CHECK(stopping.svc.target == FARO_STOPPED);
    CHECK(stopping.svc.state == FARO_STOPPING);
    CHECK(stopping.svc.pid == old_pid);

    int old_status = 0;
    CHECK(old_child.terminate_and_reap(SIGTERM, old_status));
    manager.handle_child(old_pid, old_status);

    index = manager.index_of("worker.service");
    CHECK(index >= 0);
    const faro::Unit &restarted = manager.units()[static_cast<size_t>(index)];
    CHECK(restarted.id == unit_id);
    CHECK(restarted.svc.state == FARO_STARTED);
    CHECK(restarted.svc.target == FARO_STARTED);
    CHECK(restarted.svc.pid > 1);
    CHECK(restarted.svc.generation != old_generation);

    ChildGuard new_child{restarted.svc.pid, false};
    CHECK(new_child.terminate_and_reap(SIGTERM, old_status));
    manager.handle_child(new_child.pid, old_status);
    CHECK(manager.units()[static_cast<size_t>(index)].svc.state == FARO_STOPPED);
    CHECK(manager.units()[static_cast<size_t>(index)].svc.pid == 0);
    return 0;
}


struct TimerFlag {
    bool fired = false;
};

void mark_timer_fired(void *user)
{
    static_cast<TimerFlag *>(user)->fired = true;
}

int count_open_fds()
{
    int count = 0;

    for (const auto &entry : std::filesystem::directory_iterator("/proc/self/fd")) {
        (void)entry;
        count++;
    }
    return count;
}

bool run_loop_for(faro_loop *loop, uint64_t delay_ns)
{
    TimerFlag wake;
    int timer = faro_loop_add_timer(loop, faro_now_ns() + delay_ns,
                                    mark_timer_fired, &wake);
    if (timer < 0) {
        return false;
    }
    while (!wake.fired) {
        if (faro_loop_run_once(loop, 16) < 0) {
            (void)faro_loop_cancel_timer(loop, timer);
            return false;
        }
    }
    return true;
}

const char *kTermIgnoringService =
    "type = process\n"
    "command = /bin/sh -c 'trap \"\" TERM; exec /bin/sleep 60'\n"
    "stop-timeout = 1\n"
    "restart = no\n";

int test_template_instances_expand_arguments()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("worker.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "faro-environment = TAG=$1\n"));
    CHECK(tree.write_unit("app.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "faro-environment = TAG=app-$1\n"
                          "depends-on = worker@$1.service\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("app@one", err) == 0);
    manager.advance();
    int app1 = manager.index_of("app@one.service");
    int worker1 = manager.index_of("worker@one.service");
    CHECK(app1 >= 0 && worker1 >= 0);
    CHECK(manager.units()[static_cast<size_t>(app1)].key == "app@one.service");
    CHECK(manager.units()[static_cast<size_t>(worker1)].key == "worker@one.service");
    CHECK(manager.units()[static_cast<size_t>(app1)].svc.state == FARO_STARTED);
    CHECK(manager.units()[static_cast<size_t>(worker1)].svc.state == FARO_STARTED);

    bool tag_ok = false;
    for (const auto &entry : manager.units()[static_cast<size_t>(app1)].file.spec.env) {
        if (entry.first == "TAG" && entry.second == "app-one") {
            tag_ok = true;
        }
    }
    CHECK(tag_ok);
    tag_ok = false;
    for (const auto &entry : manager.units()[static_cast<size_t>(worker1)].file.spec.env) {
        if (entry.first == "TAG" && entry.second == "one") {
            tag_ok = true;
        }
    }
    CHECK(tag_ok);
    pid_t app1_pid = manager.units()[static_cast<size_t>(app1)].main_pid;
    pid_t worker1_pid = manager.units()[static_cast<size_t>(worker1)].main_pid;
    CHECK(app1_pid > 0 && worker1_pid > 0);

    /* A second argument creates an independent instance and dependency. */
    CHECK(manager.start("app@two", err) == 0);
    manager.advance();
    int app2 = manager.index_of("app@two.service");
    int worker2 = manager.index_of("worker@two.service");
    CHECK(app2 >= 0 && worker2 >= 0);
    CHECK(manager.units()[static_cast<size_t>(worker2)].key == "worker@two.service");
    pid_t app2_pid = manager.units()[static_cast<size_t>(app2)].main_pid;
    pid_t worker2_pid = manager.units()[static_cast<size_t>(worker2)].main_pid;
    CHECK(app2_pid > 0 && worker2_pid > 0);
    CHECK(app2_pid != app1_pid && worker2_pid != worker1_pid);

    CHECK(manager.start("missing@x", err) != 0);
    CHECK(err.find("template not found") != std::string::npos);

    /* Control commands resolve template instances before the command runs. */
    CHECK(manager.ensure_instance("app@three", err) == 0);
    int app3 = manager.index_of("app@three.service");
    int worker3 = manager.index_of("worker@three.service");
    CHECK(app3 >= 0 && worker3 >= 0);
    CHECK(manager.units()[static_cast<size_t>(app3)].svc.state == FARO_STOPPED);

    CHECK(manager.stop("app@one.service", err) == 0);
    CHECK(manager.stop("app@two.service", err) == 0);
    int status = 0;
    CHECK(waitpid(app1_pid, &status, 0) == app1_pid);
    manager.handle_child(app1_pid, status);
    CHECK(waitpid(worker1_pid, &status, 0) == worker1_pid);
    manager.handle_child(worker1_pid, status);
    CHECK(waitpid(app2_pid, &status, 0) == app2_pid);
    manager.handle_child(app2_pid, status);
    CHECK(waitpid(worker2_pid, &status, 0) == worker2_pid);
    manager.handle_child(worker2_pid, status);
    return 0;
}

int test_reload_refuses_identity_change_while_running()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("app.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    int app = manager.index_of("app.service");
    CHECK(app >= 0);
    CHECK(manager.start("app.service", err) == 0);
    manager.advance();
    pid_t pid = manager.units()[static_cast<size_t>(app)].main_pid;
    CHECK(pid > 0);

    /* dinit rejects a Type= change on a running service and leaves the service
     * on its old definition. */
    CHECK(tree.write_unit("app.service",
                          "type = scripted\n"
                          "command = /bin/true\n"));
    CHECK(!manager.reload(err));
    CHECK(err.find("cannot change Type") != std::string::npos);
    CHECK(manager.units()[static_cast<size_t>(app)].file.spec.type ==
          faro::SvcType::Process);
    CHECK(manager.units()[static_cast<size_t>(app)].svc.state == FARO_STARTED);
    CHECK(manager.units()[static_cast<size_t>(app)].main_pid == pid);

    CHECK(manager.stop("app.service", err) == 0);
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    manager.handle_child(pid, status);

    /* Once stopped the same edit is accepted. */
    CHECK(manager.reload(err));
    CHECK(manager.units()[static_cast<size_t>(app)].file.spec.type ==
          faro::SvcType::Scripted);
    return 0;
}

int test_reload_single_unit_is_definition_only()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    std::string marker = tree.path + "/exec-reload-ran";
    CHECK(tree.write_unit("app.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "faro-exec-reload = /bin/touch " + marker + "\n"));
    CHECK(tree.write_unit("other.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("app.service", err) == 0);
    CHECK(manager.start("other.service", err) == 0);
    manager.advance();
    int app = manager.index_of("app.service");
    int other = manager.index_of("other.service");
    CHECK(app >= 0 && other >= 0);
    pid_t app_pid = manager.units()[static_cast<size_t>(app)].main_pid;
    pid_t other_pid = manager.units()[static_cast<size_t>(other)].main_pid;
    CHECK(app_pid > 0 && other_pid > 0);
    CHECK(!std::filesystem::exists(marker));

    /* A named reload follows dinit: it re-reads the definition without
     * running ExecReload, restarting the service, or touching other units. */
    CHECK(tree.write_unit("app.service",
                          "type = process\n"
                          "command = /bin/sleep 31\n"
                          "faro-exec-reload = /bin/touch " + marker + "\n"));
    CHECK(manager.reload_one_unit("app.service", err) == 0);
    CHECK(!manager.units()[static_cast<size_t>(app)].file.spec.exec_start.empty());
    CHECK(manager.units()[static_cast<size_t>(app)].file.spec.exec_start.back() == "31");
    CHECK(manager.units()[static_cast<size_t>(app)].svc.state == FARO_STARTED);
    CHECK(manager.units()[static_cast<size_t>(app)].main_pid == app_pid);
    CHECK(manager.units()[static_cast<size_t>(other)].main_pid == other_pid);
    CHECK(!std::filesystem::exists(marker));

    /* The single-unit path applies the same running identity checks as a
     * full reload and leaves the live process untouched when it refuses. */
    CHECK(tree.write_unit("app.service",
                          "type = scripted\n"
                          "command = /bin/true\n"));
    CHECK(manager.reload_one_unit("app.service", err) != 0);
    CHECK(err.find("cannot change Type") != std::string::npos);
    CHECK(manager.units()[static_cast<size_t>(app)].svc.state == FARO_STARTED);
    CHECK(manager.units()[static_cast<size_t>(app)].main_pid == app_pid);
    CHECK(manager.units()[static_cast<size_t>(app)].file.spec.type ==
          faro::SvcType::Process);
    CHECK(tree.write_unit("app.service",
                          "type = process\n"
                          "command = /bin/sleep 31\n"
                          "faro-exec-reload = /bin/touch " + marker + "\n"));

    /* dinit loads an unloaded service when asked to reload it. */
    CHECK(tree.write_unit("later.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));
    CHECK(manager.reload_one_unit("later.service", err) == 0);
    int later = manager.index_of("later.service");
    CHECK(later >= 0);
    CHECK(manager.units()[static_cast<size_t>(later)].svc.state == FARO_STOPPED);

    /* A definition change that would create a hard cycle is refused and the
     * old definition is kept. */
    CHECK(tree.write_unit("a.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));
    CHECK(tree.write_unit("b.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = a.service\n"));
    CHECK(manager.reload(err));
    int a = manager.index_of("a.service");
    CHECK(a >= 0);
    CHECK(tree.write_unit("a.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = b.service\n"));
    CHECK(manager.reload_one_unit("a.service", err) != 0);
    CHECK(err.find("cycle") != std::string::npos);
    CHECK(manager.units()[static_cast<size_t>(a)].file.spec.requires_names.empty());

    /* Template instances can be reloaded before they are loaded; this
     * instantiates them and expands $1 from the current template. */
    CHECK(tree.write_unit("slug.service",
                          "type = process\n"
                          "command = /bin/sleep $1\n"));
    CHECK(manager.reload_one_unit("slug@7", err) == 0);
    int slug = manager.index_of("slug@7");
    CHECK(slug >= 0);
    CHECK(manager.units()[static_cast<size_t>(slug)].file.spec.exec_start.back() == "7");

    /* A newly referenced parameterised dependency is instantiated before the
     * single-unit reload resolves the graph. */
    CHECK(tree.write_unit("child.service",
                          "type = process\n"
                          "command = /bin/sleep $1\n"));
    CHECK(tree.write_unit("parent.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = child@$1.service\n"));
    CHECK(manager.reload_one_unit("parent@9", err) == 0);
    CHECK(manager.index_of("parent@9") >= 0);
    int child = manager.index_of("child@9");
    CHECK(child >= 0);
    CHECK(manager.units()[static_cast<size_t>(child)].file.spec.exec_start.back() == "9");

    /* An invalid timer is refused before it enters the unit table. */
    CHECK(tree.write_unit("bad.timer",
                          "type = timer\n"
                          "faro-unit = app.service\n"
                          "faro-on-calendar = nonsense\n"));
    CHECK(manager.reload_one_unit("bad.timer", err) != 0);
    CHECK(err.find("invalid timer") != std::string::npos);
    CHECK(manager.index_of("bad.timer") < 0);

    CHECK(manager.stop("app.service", err, true) == 0);
    CHECK(manager.stop("other.service", err, true) == 0);
    int status = 0;
    if (app_pid > 0) {
        CHECK(waitpid(app_pid, &status, 0) == app_pid);
        manager.handle_child(app_pid, status);
    }
    if (other_pid > 0) {
        CHECK(waitpid(other_pid, &status, 0) == other_pid);
        manager.handle_child(other_pid, status);
    }
    return 0;
}

int test_reload_preserves_stop_timeout_escalation()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("worker.service", kTermIgnoringService));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("worker.service", err) == 0);

    int index = manager.index_of("worker.service");
    CHECK(index >= 0);
    pid_t pid = manager.units()[static_cast<size_t>(index)].svc.pid;
    int main_pidfd = manager.units()[static_cast<size_t>(index)].main_pidfd;
    uint64_t start_ticks =
        manager.units()[static_cast<size_t>(index)].main_start_ticks;
    CHECK(pid > 1);
    CHECK(start_ticks > 0);
    ChildGuard child{pid, false};
    CHECK(wait_for_comm(pid, "sleep"));

    CHECK(manager.stop("worker.service", err) == 0);
    index = manager.index_of("worker.service");
    CHECK(index >= 0);
    CHECK(manager.units()[static_cast<size_t>(index)].svc.state == FARO_STOPPING);
    CHECK(manager.units()[static_cast<size_t>(index)].stop_timer >= 0);

    /* Reload must not silently remove the only timeout path for a process
     * that ignored its initial stop signal. */
    CHECK(manager.reload(err));
    index = manager.index_of("worker.service");
    CHECK(index >= 0);
    CHECK(manager.units()[static_cast<size_t>(index)].svc.state == FARO_STOPPING);
    /* Reload must carry the pinned identity across, not just the pid. */
    CHECK(manager.units()[static_cast<size_t>(index)].main_pidfd == main_pidfd);
    CHECK(manager.units()[static_cast<size_t>(index)].main_start_ticks ==
          start_ticks);

    /* A second reload must not grant a fresh full stop-timeout. */
    CHECK(run_loop_for(&loop.loop, 300ull * 1000000ull));
    index = manager.index_of("worker.service");
    CHECK(index >= 0);
    CHECK(manager.units()[static_cast<size_t>(index)].svc.state == FARO_STOPPING);
    CHECK(manager.reload(err));
    CHECK(run_loop_for(&loop.loop, 800ull * 1000000ull));

    int status = 0;
    pid_t reaped;
    do {
        reaped = waitpid(pid, &status, WNOHANG);
    } while (reaped < 0 && errno == EINTR);
    CHECK(reaped == pid);
    child.reaped = true;
    manager.handle_child(pid, status);

    index = manager.index_of("worker.service");
    CHECK(index >= 0);
    CHECK(manager.units()[static_cast<size_t>(index)].svc.state == FARO_STOPPED);
    CHECK(manager.units()[static_cast<size_t>(index)].svc.pid == 0);
    return 0;
}



int test_reload_preserves_pending_restart()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);

    const std::string marker = tree.path + "/first-attempt";
    const std::string command =
        "type = process\n"
        "command = /bin/sh -c 'if [ ! -e " + marker +
        " ]; then : > " + marker + "; exit 1; fi; exec /bin/sleep 60'\n"
        "restart = on-failure\n"
        "restart-delay = 1\n"
        "restart-limit-count = 2\n";
    CHECK(tree.write_unit("worker.service", command));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("worker.service", err) == 0);

    int index = manager.index_of("worker.service");
    CHECK(index >= 0);
    pid_t first_pid = manager.units()[static_cast<size_t>(index)].svc.pid;
    uint64_t old_generation = manager.units()[static_cast<size_t>(index)].svc.generation;
    CHECK(first_pid > 1);
    ChildGuard first_child{first_pid, false};

    int first_status = 0;
    pid_t waited;
    do {
        waited = waitpid(first_pid, &first_status, 0);
    } while (waited < 0 && errno == EINTR);
    CHECK(waited == first_pid);
    first_child.reaped = true;
    CHECK(WIFEXITED(first_status));
    CHECK(WEXITSTATUS(first_status) != 0);
    manager.handle_child(first_pid, first_status);

    index = manager.index_of("worker.service");
    CHECK(index >= 0);
    const faro::Unit &waiting = manager.units()[static_cast<size_t>(index)];
    CHECK(waiting.svc.state == FARO_STOPPED);
    CHECK(waiting.svc.target == FARO_STARTED);
    CHECK(waiting.restart_pending);
    CHECK(waiting.restart_timer >= 0);

    /* Reload must preserve the scheduled retry, not merely the desired target. */
    CHECK(manager.reload(err));

    /* A second reload must not grant a fresh full restart-delay. */
    CHECK(run_loop_for(&loop.loop, 300ull * 1000000ull));
    index = manager.index_of("worker.service");
    CHECK(index >= 0);
    CHECK(manager.units()[static_cast<size_t>(index)].restart_pending);
    CHECK(manager.reload(err));
    CHECK(run_loop_for(&loop.loop, 800ull * 1000000ull));

    index = manager.index_of("worker.service");
    CHECK(index >= 0);
    const faro::Unit &restarted = manager.units()[static_cast<size_t>(index)];
    pid_t restarted_pid = restarted.svc.pid;
    ChildGuard child{restarted_pid, false};
    CHECK(restarted.svc.state == FARO_STARTED);
    CHECK(restarted.svc.target == FARO_STARTED);
    CHECK(restarted_pid > 1);
    CHECK(restarted.svc.generation > old_generation);
    int status = 0;
    CHECK(child.terminate_and_reap(SIGTERM, status));
    manager.handle_child(child.pid, status);
    return 0;
}



int test_stop_timeout_survives_timer_exhaustion()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("worker.service", kTermIgnoringService));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("worker.service", err) == 0);

    int index = manager.index_of("worker.service");
    CHECK(index >= 0);
    pid_t pid = manager.units()[static_cast<size_t>(index)].svc.pid;
    CHECK(pid > 1);
    ChildGuard child{pid, false};
    CHECK(wait_for_comm(pid, "sleep"));

    /* Exhaust the one-shot timer table before stop arms its timeout. */
    TimerFlag long_lived;
    for (int i = 0; i < FARO_MAX_TIMERS; i++) {
        int slot = faro_loop_add_timer(&loop.loop,
                                       faro_now_ns() + 3600ull * 1000000000ull,
                                       mark_timer_fired, &long_lived);
        CHECK(slot >= 0);
    }

    CHECK(manager.stop("worker.service", err) == 0);
    index = manager.index_of("worker.service");
    CHECK(index >= 0);
    CHECK(manager.units()[static_cast<size_t>(index)].svc.state == FARO_STOPPING);
    CHECK(manager.units()[static_cast<size_t>(index)].stop_timer < 0);
    CHECK(manager.units()[static_cast<size_t>(index)].stop_deadline_ns != 0);

    /* The manager tick must enforce the saved deadline without a timer slot. */
    int status = 0;
    pid_t reaped = 0;
    for (int attempt = 0; attempt < 40 && reaped == 0; attempt++) {
        manager.advance();
        pid_t result;
        do {
            result = waitpid(pid, &status, WNOHANG);
        } while (result < 0 && errno == EINTR);
        if (result == pid) {
            reaped = pid;
        } else {
            usleep(100000);
        }
    }
    CHECK(reaped == pid);
    child.reaped = true;
    manager.handle_child(pid, status);
    manager.advance();

    index = manager.index_of("worker.service");
    CHECK(index >= 0);
    CHECK(manager.units()[static_cast<size_t>(index)].svc.state == FARO_STOPPED);
    CHECK(manager.units()[static_cast<size_t>(index)].svc.pid == 0);
    return 0;
}

int test_repeated_stop_keeps_remaining_timeout()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("worker.service", kTermIgnoringService));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("worker.service", err) == 0);

    int index = manager.index_of("worker.service");
    CHECK(index >= 0);
    pid_t pid = manager.units()[static_cast<size_t>(index)].svc.pid;
    CHECK(pid > 1);
    ChildGuard child{pid, false};
    CHECK(wait_for_comm(pid, "sleep"));

    /* Exhaust the table, then free two slots: one for the repeated stop and
     * one for the loop wakeup used to observe that the child is still alive. */
    TimerFlag long_lived;
    int free_slot_a = -1;
    int free_slot_b = -1;
    for (int i = 0; i < FARO_MAX_TIMERS; i++) {
        int slot = faro_loop_add_timer(&loop.loop,
                                       faro_now_ns() + 3600ull * 1000000000ull,
                                       mark_timer_fired, &long_lived);
        CHECK(slot >= 0);
        if (free_slot_a < 0) {
            free_slot_a = slot;
        } else if (free_slot_b < 0) {
            free_slot_b = slot;
        }
    }
    CHECK(manager.stop("worker.service", err) == 0);
    index = manager.index_of("worker.service");
    CHECK(index >= 0);
    CHECK(manager.units()[static_cast<size_t>(index)].svc.state == FARO_STOPPING);
    CHECK(manager.units()[static_cast<size_t>(index)].stop_timer < 0);
    CHECK(manager.units()[static_cast<size_t>(index)].stop_deadline_ns != 0);

    /* A second stop must keep the original deadline.  With one free slot it
     * used to arm the timeout at zero and kill the still-dying process at
     * once instead of waiting out TimeoutStopSec. */
    CHECK(free_slot_a >= 0 && free_slot_b >= 0);
    (void)faro_loop_cancel_timer(&loop.loop, free_slot_a);
    (void)faro_loop_cancel_timer(&loop.loop, free_slot_b);
    int status = 0;
    CHECK(manager.stop("worker.service", err) == 0);
    CHECK(run_loop_for(&loop.loop, 100ull * 1000000ull));
    CHECK(waitpid(pid, &status, WNOHANG) == 0);
    CHECK(run_loop_for(&loop.loop, 1200ull * 1000000ull));

    pid_t reaped = 0;
    for (int attempt = 0; attempt < 20 && reaped == 0; attempt++) {
        pid_t result;
        do {
            result = waitpid(pid, &status, WNOHANG);
        } while (result < 0 && errno == EINTR);
        if (result == pid) {
            reaped = pid;
        } else {
            usleep(100000);
        }
    }
    CHECK(reaped == pid);
    child.reaped = true;
    manager.handle_child(pid, status);
    manager.advance();
    index = manager.index_of("worker.service");
    CHECK(index >= 0);
    CHECK(manager.units()[static_cast<size_t>(index)].svc.state == FARO_STOPPED);
    return 0;
}

int test_start_timeout_survives_timer_exhaustion()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("worker.service",
                          "type = scripted\n"
                          "command = /bin/sh -c 'trap \"\" TERM; exec /bin/sleep 60'\n"
                          "start-timeout = 1\n"
                          "restart = no\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));

    /* Exhaust the table before start arms its timeout. */
    TimerFlag long_lived;
    for (int i = 0; i < FARO_MAX_TIMERS; i++) {
        CHECK(faro_loop_add_timer(&loop.loop,
                                  faro_now_ns() + 3600ull * 1000000000ull,
                                  mark_timer_fired, &long_lived) >= 0);
    }

    CHECK(manager.start("worker.service", err) == 0);
    int index = manager.index_of("worker.service");
    CHECK(index >= 0);
    const faro::Unit &unit = manager.units()[static_cast<size_t>(index)];
    pid_t pid = unit.main_pid > 0 ? unit.main_pid : unit.svc.pid;
    CHECK(pid > 1);
    ChildGuard child{pid, false};
    CHECK(manager.units()[static_cast<size_t>(index)].svc.state == FARO_STARTING);
    CHECK(manager.units()[static_cast<size_t>(index)].start_timer < 0);
    CHECK(manager.units()[static_cast<size_t>(index)].start_deadline_ns != 0);

    int status = 0;
    pid_t reaped = 0;
    for (int attempt = 0; attempt < 40 && reaped == 0; attempt++) {
        manager.advance();
        pid_t result;
        do {
            result = waitpid(pid, &status, WNOHANG);
        } while (result < 0 && errno == EINTR);
        if (result == pid) {
            reaped = pid;
        } else {
            usleep(100000);
        }
    }
    CHECK(reaped == pid);
    child.reaped = true;
    manager.handle_child(pid, status);
    manager.advance();

    index = manager.index_of("worker.service");
    CHECK(index >= 0);
    CHECK(manager.units()[static_cast<size_t>(index)].svc.state == FARO_STOPPED);
    return 0;
}

int test_mount_timeout_survives_timer_exhaustion()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    const std::string where = tree.path + "/mountpoint";
    CHECK(tree.write_unit("data.mount",
                          "type = mount\n"
                          "what = none\n"
                          "where = " + where + "\n"
                          "fstype = tmpfs\n"
                          "faro-mount-timeout = 1\n"
                          "faro-mount-failure = continue\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));

    TimerFlag long_lived;
    for (int i = 0; i < FARO_MAX_TIMERS; i++) {
        CHECK(faro_loop_add_timer(&loop.loop,
                                  faro_now_ns() + 3600ull * 1000000000ull,
                                  mark_timer_fired, &long_lived) >= 0);
    }

    g_block_mount = 1;
    CHECK(manager.start("data.mount", err) == 0);
    g_block_mount = 0;
    int index = manager.index_of("data.mount");
    CHECK(index >= 0);
    pid_t pid = manager.units()[static_cast<size_t>(index)].mount_pid;
    CHECK(pid > 1);
    ChildGuard child{pid, false};
    CHECK(manager.units()[static_cast<size_t>(index)].svc.state == FARO_STARTING);
    CHECK(manager.units()[static_cast<size_t>(index)].mount_timer < 0);
    CHECK(manager.units()[static_cast<size_t>(index)].mount_deadline_ns != 0);

    int status = 0;
    pid_t reaped = 0;
    for (int attempt = 0; attempt < 40 && reaped == 0; attempt++) {
        manager.advance();
        pid_t result;
        do {
            result = waitpid(pid, &status, WNOHANG);
        } while (result < 0 && errno == EINTR);
        if (result == pid) {
            reaped = pid;
        } else {
            usleep(100000);
        }
    }
    CHECK(reaped == pid);
    child.reaped = true;
    manager.handle_child(pid, status);
    manager.advance();

    index = manager.index_of("data.mount");
    CHECK(index >= 0);
    CHECK(manager.units()[static_cast<size_t>(index)].svc.state == FARO_STOPPED);
    CHECK(manager.units()[static_cast<size_t>(index)].mount_pid == 0);
    CHECK(!manager.units()[static_cast<size_t>(index)].mount_orphan);
    return 0;
}

int test_start_timeout_covers_exec_start_post()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("worker.service",
                          "type = process\n"
                          "command = /bin/sh -c 'trap \"\" TERM; exec /bin/sleep 60'\n"
                          "faro-exec-start-post = /bin/sh -c 'trap \"\" TERM; exec /bin/sleep 60'\n"
                          "start-timeout = 1\n"
                          "restart = no\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));

    TimerFlag long_lived;
    for (int i = 0; i < FARO_MAX_TIMERS; i++) {
        CHECK(faro_loop_add_timer(&loop.loop,
                                  faro_now_ns() + 3600ull * 1000000000ull,
                                  mark_timer_fired, &long_lived) >= 0);
    }

    CHECK(manager.start("worker.service", err) == 0);
    int index = manager.index_of("worker.service");
    CHECK(index >= 0);
    const faro::Unit &unit = manager.units()[static_cast<size_t>(index)];
    pid_t main_pid = unit.main_pid;
    pid_t aux_pid = unit.aux_pid;
    CHECK(main_pid > 1);
    CHECK(aux_pid > 1);
    ChildGuard main_child{main_pid, false};
    ChildGuard aux_child{aux_pid, false};
    CHECK(unit.svc.state == FARO_STARTED);
    CHECK(unit.stage == faro::Stage::Post);
    CHECK(unit.start_timer < 0);
    CHECK(unit.start_deadline_ns != 0);

    int main_reaped = 0;
    int aux_reaped = 0;
    int main_status = 0;
    int aux_status = 0;
    for (int attempt = 0; attempt < 40 && (!main_reaped || !aux_reaped); attempt++) {
        manager.advance();
        if (!main_reaped) {
            pid_t r = waitpid(main_pid, &main_status, WNOHANG);
            if (r == main_pid) {
                main_reaped = 1;
            }
        }
        if (!aux_reaped) {
            pid_t r = waitpid(aux_pid, &aux_status, WNOHANG);
            if (r == aux_pid) {
                aux_reaped = 1;
            }
        }
        if (!main_reaped || !aux_reaped) {
            usleep(100000);
        }
    }
    CHECK(main_reaped && aux_reaped);
    main_child.reaped = true;
    aux_child.reaped = true;
    manager.handle_child(main_pid, main_status);
    manager.handle_child(aux_pid, aux_status);
    manager.advance();

    index = manager.index_of("worker.service");
    CHECK(index >= 0);
    CHECK(manager.units()[static_cast<size_t>(index)].svc.state == FARO_STOPPED);
    return 0;
}

int test_restart_timer_survives_timer_exhaustion()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    const std::string marker = tree.path + "/first-attempt";
    CHECK(tree.write_unit("worker.service",
                          "type = process\n"
                          "command = /bin/sh -c 'if [ ! -e " + marker +
                          " ]; then : > " + marker + "; exit 1; fi; exec /bin/sleep 60'\n"
                          "restart = on-failure\n"
                          "restart-delay = 1\n"
                          "restart-limit-count = 2\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));

    TimerFlag long_lived;
    for (int i = 0; i < FARO_MAX_TIMERS; i++) {
        CHECK(faro_loop_add_timer(&loop.loop,
                                  faro_now_ns() + 3600ull * 1000000000ull,
                                  mark_timer_fired, &long_lived) >= 0);
    }

    CHECK(manager.start("worker.service", err) == 0);
    int index = manager.index_of("worker.service");
    CHECK(index >= 0);
    pid_t first_pid = manager.units()[static_cast<size_t>(index)].svc.pid;
    CHECK(first_pid > 1);
    ChildGuard first_child{first_pid, false};
    int status = 0;
    pid_t waited;
    do {
        waited = waitpid(first_pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    CHECK(waited == first_pid);
    first_child.reaped = true;
    manager.handle_child(first_pid, status);

    index = manager.index_of("worker.service");
    CHECK(index >= 0);
    const faro::Unit &u = manager.units()[static_cast<size_t>(index)];
    CHECK(u.restart_pending);
    CHECK(u.restart_timer < 0);
    CHECK(u.restart_deadline_ns != 0);

    auto old_generation = u.svc.generation;
    pid_t second_pid = 0;
    for (int attempt = 0; attempt < 30 && second_pid == 0; attempt++) {
        manager.advance();
        index = manager.index_of("worker.service");
        CHECK(index >= 0);
        const faro::Unit &now_unit = manager.units()[static_cast<size_t>(index)];
        if (now_unit.svc.generation > old_generation && now_unit.svc.pid > 1) {
            second_pid = now_unit.svc.pid;
            break;
        }
        usleep(100000);
    }
    CHECK(second_pid > 1);
    ChildGuard second_child{second_pid, false};
    index = manager.index_of("worker.service");
    CHECK(index >= 0);
    CHECK(manager.units()[static_cast<size_t>(index)].svc.generation > old_generation);
    CHECK(manager.units()[static_cast<size_t>(index)].svc.state == FARO_STARTED);

    CHECK(manager.stop("worker.service", err) == 0);
    pid_t reaped;
    do {
        reaped = waitpid(second_pid, &status, 0);
    } while (reaped < 0 && errno == EINTR);
    CHECK(reaped == second_pid);
    second_child.reaped = true;
    manager.handle_child(second_pid, status);
    manager.advance();
    index = manager.index_of("worker.service");
    CHECK(index >= 0);
    CHECK(manager.units()[static_cast<size_t>(index)].svc.state == FARO_STOPPED);
    return 0;
}

int test_manual_start_cancels_pending_automatic_restart()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);

    const std::string marker = tree.path + "/first-attempt";
    const std::string command =
        "type = process\n"
        "command = /bin/sh -c 'if [ ! -e " + marker +
        " ]; then : > " + marker + "; exit 1; fi; exec /bin/sleep 60'\n"
        "restart = on-failure\n"
        "restart-delay = 5\n"
        "restart-limit-count = 2\n";
    CHECK(tree.write_unit("worker.service", command));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("worker.service", err) == 0);

    int index = manager.index_of("worker.service");
    CHECK(index >= 0);
    pid_t first_pid = manager.units()[static_cast<size_t>(index)].svc.pid;
    CHECK(first_pid > 1);
    ChildGuard first_child{first_pid, false};

    int first_status = 0;
    pid_t waited;
    do {
        waited = waitpid(first_pid, &first_status, 0);
    } while (waited < 0 && errno == EINTR);
    CHECK(waited == first_pid);
    first_child.reaped = true;
    CHECK(WIFEXITED(first_status));
    CHECK(WEXITSTATUS(first_status) != 0);
    manager.handle_child(first_pid, first_status);

    index = manager.index_of("worker.service");
    CHECK(index >= 0);
    CHECK(manager.units()[static_cast<size_t>(index)].restart_pending);
    CHECK(manager.units()[static_cast<size_t>(index)].restart_timer >= 0);

    /* An explicit start supersedes the delayed automatic retry. */
    CHECK(manager.start("worker.service", err) == 0);
    index = manager.index_of("worker.service");
    CHECK(index >= 0);
    pid_t manual_pid = manager.units()[static_cast<size_t>(index)].svc.pid;
    int restart_timer_after_manual_start =
        manager.units()[static_cast<size_t>(index)].restart_timer;
    bool restart_pending_after_manual_start =
        manager.units()[static_cast<size_t>(index)].restart_pending;
    uint64_t restart_deadline_after_manual_start =
        manager.units()[static_cast<size_t>(index)].restart_deadline_ns;
    CHECK(manual_pid > 1);
    ChildGuard manual_child{manual_pid, false};
    CHECK(wait_for_comm(manual_pid, "sleep"));
    CHECK(manager.units()[static_cast<size_t>(index)].svc.state == FARO_STARTED);

    /* Stop performs cleanup so a failing assertion cannot leave a timer or child. */
    CHECK(manager.stop("worker.service", err) == 0);
    int status = 0;
    CHECK(manual_child.terminate_and_reap(SIGTERM, status));
    manager.handle_child(manual_pid, status);

    CHECK(restart_timer_after_manual_start < 0);
    CHECK(!restart_pending_after_manual_start);
    CHECK(restart_deadline_after_manual_start == 0);
    return 0;
}

int test_timer_unit_rearms_after_slot_exhaustion()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("worker.service", "type = process\ncommand = /bin/true\n"));
    CHECK(tree.write_unit("tick.timer",
                          "faro-on-boot = 1\n"
                          "faro-unit = worker.service\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));

    TimerFlag long_lived;
    int first_slot = -1;
    for (int i = 0; i < FARO_MAX_TIMERS; i++) {
        int slot = faro_loop_add_timer(&loop.loop,
                                       faro_now_ns() + 3600ull * 1000000000ull,
                                       mark_timer_fired, &long_lived);
        CHECK(slot >= 0);
        if (first_slot < 0) {
            first_slot = slot;
        }
    }

    CHECK(manager.start("tick.timer", err) == 0);
    int index = manager.index_of("tick.timer");
    CHECK(index >= 0);
    CHECK(manager.units()[static_cast<size_t>(index)].timer_id < 0);
    CHECK(manager.units()[static_cast<size_t>(index)].timer_arm_failed);

    /* Freeing one slot must let the next manager tick re-arm the one-shot
     * OnBoot timer instead of silently skipping it forever. */
    (void)faro_loop_cancel_timer(&loop.loop, first_slot);
    manager.advance();
    index = manager.index_of("tick.timer");
    CHECK(index >= 0);
    CHECK(manager.units()[static_cast<size_t>(index)].timer_id >= 0);
    CHECK(!manager.units()[static_cast<size_t>(index)].timer_arm_failed);

    CHECK(manager.stop("tick.timer", err) == 0);
    return 0;
}

int test_mount_result_releases_fd_tag_once()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    const std::string where = tree.path + "/mountpoint";
    CHECK(std::filesystem::create_directories(where));
    CHECK(tree.write_unit("data.mount",
                          "type = mount\n"
                          "what = none\n"
                          "where = " + where + "\n"
                          "fstype = tmpfs\n"
                          "faro-mount-failure = continue\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));

    /* Interpose mount(2) so the helper reports success without needing
     * privileges; the fd-tag ownership path is what this test covers. */
    g_mount_fake_rc = 0;
    CHECK(manager.start("data.mount", err) == 0);
    for (int attempt = 0; attempt < 10; attempt++) {
        if (!run_loop_for(&loop.loop, 100ull * 1000000ull)) {
            g_mount_fake_rc = -999;
            return 1;
        }
        int index = manager.index_of("data.mount");

        CHECK(index >= 0);
        if (manager.units()[static_cast<size_t>(index)].svc.state == FARO_STARTED) {
            break;
        }
    }
    g_mount_fake_rc = -999;
    int index = manager.index_of("data.mount");
    CHECK(index >= 0);
    CHECK(manager.units()[static_cast<size_t>(index)].svc.state == FARO_STARTED);
    CHECK(manager.units()[static_cast<size_t>(index)].mount_fd < 0);
    CHECK(manager.units()[static_cast<size_t>(index)].mount_fd_tag == nullptr);
    CHECK(manager.stop("data.mount", err) == 0);
    return 0;
}


int test_timer_natural_end_releases_dependencies()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("dep.service", kSleeper));
    CHECK(tree.write_unit("once.timer",
                          "type = timer\n"
                          "depends-on = dep.service\n"
                          "faro-unit = dep.service\n"
                          "faro-on-active = 0.01\n"
                          "faro-accuracy-sec = 0\n"
                          "faro-remain-after-elapse = no\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("once.timer", err) == 0);

    int dep_index = manager.index_of("dep.service");
    CHECK(dep_index >= 0);
    CHECK(manager.units()[static_cast<size_t>(dep_index)].svc.state == FARO_STARTED);
    ChildGuard dep_child{manager.units()[static_cast<size_t>(dep_index)].svc.pid, false};
    CHECK(dep_child.pid > 1);

    int timer_index = manager.index_of("once.timer");
    CHECK(timer_index >= 0);
    CHECK(run_loop_for(&loop.loop, 300ull * 1000000ull));
    CHECK(timer_index >= 0);
    CHECK(manager.units()[static_cast<size_t>(timer_index)].svc.state == FARO_STOPPED);
    CHECK(manager.units()[static_cast<size_t>(dep_index)].svc.target == FARO_STOPPED);

    int status = 0;
    pid_t reaped = 0;
    for (int attempt = 0; attempt < 20 && reaped == 0; attempt++) {
        pid_t result;

        do {
            result = waitpid(dep_child.pid, &status, WNOHANG);
        } while (result < 0 && errno == EINTR);
        if (result == dep_child.pid) {
            reaped = result;
        } else {
            usleep(100000);
        }
    }
    CHECK(reaped == dep_child.pid);
    dep_child.reaped = true;
    manager.handle_child(reaped, status);
    manager.advance();
    return 0;
}

int test_on_unit_active_fires_once_per_activation()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("worker.service",
                          "type = scripted\n"
                          "command = /bin/true\n"
                          "stop-timeout = 0\n"
                          "faro-remain-after-exit = yes\n"));
    CHECK(tree.write_unit("active.timer",
                          "type = timer\n"
                          "faro-unit = worker.service\n"
                          "faro-on-unit-active = 0.05\n"
                          "faro-accuracy-sec = 0\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("worker.service", err) == 0);
    CHECK(manager.start("active.timer", err) == 0);

    int timer_index = manager.index_of("active.timer");
    CHECK(timer_index >= 0);
    bool fired = false;

    for (int attempt = 0; attempt < 10; attempt++) {
        CHECK(run_loop_for(&loop.loop, 50ull * 1000000ull));
        timer_index = manager.index_of("active.timer");
        CHECK(timer_index >= 0);
        if (manager.units()[static_cast<size_t>(timer_index)].timer_last_wall != 0) {
            fired = true;
            break;
        }
    }
    CHECK(fired);
    CHECK(manager.units()[static_cast<size_t>(timer_index)].timer_id < 0);

    /* The target stayed active. A second interval would be a repeating
     * OnUnitActiveSec, which systemd does not implement. */
    CHECK(run_loop_for(&loop.loop, 200ull * 1000000ull));
    timer_index = manager.index_of("active.timer");
    CHECK(timer_index >= 0);
    CHECK(manager.units()[static_cast<size_t>(timer_index)].timer_id < 0);

    CHECK(manager.stop("active.timer", err) == 0);
    CHECK(manager.stop("worker.service", err) == 0);
    int worker_index = manager.index_of("worker.service");
    CHECK(worker_index >= 0);
    for (int attempt = 0; attempt < 20 &&
                            manager.units()[static_cast<size_t>(worker_index)].svc.state !=
                                FARO_STOPPED;
         attempt++) {
        CHECK(run_loop_for(&loop.loop, 50ull * 1000000ull));
    }
    CHECK(manager.units()[static_cast<size_t>(worker_index)].svc.state == FARO_STOPPED);
    return 0;
}

int test_on_unit_inactive_fires_once_per_stop()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("worker.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "stop-timeout = 0\n"));
    CHECK(tree.write_unit("inactive.timer",
                          "type = timer\n"
                          "faro-unit = worker.service\n"
                          "faro-on-unit-inactive = 0.05\n"
                          "faro-accuracy-sec = 0\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("worker.service", err) == 0);
    int worker_index = manager.index_of("worker.service");
    CHECK(worker_index >= 0);
    ChildGuard child{manager.units()[static_cast<size_t>(worker_index)].svc.pid, false};
    CHECK(child.pid > 1);
    CHECK(manager.start("inactive.timer", err) == 0);
    CHECK(run_loop_for(&loop.loop, 50ull * 1000000ull));
    manager.advance();
    CHECK(manager.stop("worker.service", err) == 0);
    manager.advance();

    int timer_index = manager.index_of("inactive.timer");
    CHECK(timer_index >= 0);
    bool fired = false;

    for (int attempt = 0; attempt < 20; attempt++) {
        CHECK(run_loop_for(&loop.loop, 50ull * 1000000ull));
        manager.advance();
        timer_index = manager.index_of("inactive.timer");
        CHECK(timer_index >= 0);
        if (manager.units()[static_cast<size_t>(timer_index)].timer_last_wall != 0) {
            fired = true;
            break;
        }
        manager.advance();
    }
    CHECK(fired);
    timer_index = manager.index_of("inactive.timer");
    CHECK(timer_index >= 0);
    CHECK(manager.units()[static_cast<size_t>(timer_index)].timer_id < 0);

    int status = 0;
    pid_t reaped = 0;
    for (int attempt = 0; attempt < 20 && reaped == 0; attempt++) {
        pid_t result;

        do {
            result = waitpid(child.pid, &status, WNOHANG);
        } while (result < 0 && errno == EINTR);
        if (result == child.pid) {
            reaped = result;
        } else {
            usleep(100000);
        }
    }
    CHECK(reaped == child.pid);
    child.reaped = true;
    manager.handle_child(reaped, status);
    manager.advance();
    CHECK(manager.stop("inactive.timer", err) == 0);
    return 0;
}

int control_connect(const std::string &path)
{
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }
    struct sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    std::snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path.c_str());
    if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        (void)close(fd);
        return -1;
    }
    struct timeval tv {2, 0};
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return fd;
}

bool control_send(int fd, const std::string &request)
{
    std::string line = request + "\n";
    return write(fd, line.data(), line.size()) == static_cast<ssize_t>(line.size());
}

std::string control_read_line(int fd)
{
    std::string out;
    char buf[4096];

    while (out.find('\n') == std::string::npos) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n <= 0) {
            break;
        }
        out.append(buf, static_cast<size_t>(n));
    }
    size_t nl = out.find('\n');
    return nl == std::string::npos ? out : out.substr(0, nl);
}

std::string control_read_exact(int fd, size_t need)
{
    std::string out;
    char buf[1024];

    while (out.size() < need) {
        ssize_t n = read(fd, buf, std::min(sizeof(buf), need - out.size()));
        if (n <= 0) {
            break;
        }
        out.append(buf, static_cast<size_t>(n));
    }
    return out;
}

bool control_write_bytes(int fd, const std::string &bytes)
{
    size_t sent = 0;

    while (sent < bytes.size()) {
        ssize_t n = write(fd, bytes.data() + sent, bytes.size() - sent);
        if (n <= 0) {
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

/* Read one dinit binary packet, skipping service-event packets.  Returns the
 * reply type byte, or 0 on EOF.  Event packets are counted in *events. */
int control_read_reply(int fd, size_t &events)
{
    for (;;) {
        std::string first = control_read_exact(fd, 1);
        if (first.size() != 1) {
            return 0;
        }
        unsigned char type = static_cast<unsigned char>(first[0]);

        if (type == 100 || type == 101) {
            std::string second = control_read_exact(fd, 1);
            if (second.size() != 1) {
                return 0;
            }
            unsigned char len = static_cast<unsigned char>(second[0]);
            if (len < 2) {
                return 0;
            }
            std::string rest = control_read_exact(fd, static_cast<size_t>(len - 2));
            if (rest.size() != static_cast<size_t>(len - 2)) {
                return 0;
            }
            events++;
            continue;
        }
        return type;
    }
}

std::string dinit_name_packet(unsigned char cmd, const std::string &name)
{
    std::string out;

    out.push_back(static_cast<char>(cmd));
    uint16_t len = static_cast<uint16_t>(name.size());
    out.append(reinterpret_cast<const char *>(&len), sizeof(len));
    out += name;
    return out;
}

std::string dinit_handle_packet(unsigned char cmd, uint8_t flags, uint32_t handle)
{
    std::string out;

    out.push_back(static_cast<char>(cmd));
    out.push_back(static_cast<char>(flags));
    out.append(reinterpret_cast<const char *>(&handle), sizeof(handle));
    return out;
}

int test_bare_ipv6_listen_is_rejected()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("bad.socket",
                          "type = socket\n"
                          "faro-listen-stream = ::1\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("bad.socket", err) != 0);
    return 0;
}

int test_control_named_reload_and_environment_events()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    std::string marker = tree.path + "/control-exec-reload";
    CHECK(tree.write_unit("app.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "faro-exec-reload = /bin/touch " + marker + "\n"));
    CHECK(tree.write_unit("idle.service",
                          "type = process\n"
                          "command = /bin/true\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("app.service", err) == 0);
    manager.advance();
    int app = manager.index_of("app.service");
    CHECK(app >= 0);
    pid_t app_pid = manager.units()[static_cast<size_t>(app)].main_pid;
    CHECK(app_pid > 0);
    CHECK(manager.units()[static_cast<size_t>(app)].svc.state == FARO_STARTED);
    const std::string path = tree.path + "/control.sock";
    faro::Control control(&loop.loop, manager, path);
    CHECK(control.listen(err));

    int client = control_connect(path);
    CHECK(client >= 0);
    CHECK(control_send(client, "{\"req\":\"1\",\"cmd\":\"query-load-mech\",\"name\":\"app.service\"}"));
    CHECK(run_loop_for(&loop.loop, 200ull * 1000000ull));
    std::string reply = control_read_line(client);
    CHECK(reply.find("\"dinit_reply\":64") != std::string::npos);
    CHECK(reply.find("\"mechanism\":\"file\"") != std::string::npos);

    /* Reply codes come from the internal error class, not message text. */
    CHECK(control_send(client, "{\"req\":\"2a\",\"cmd\":\"start\",\"name\":\"missing.service\"}"));
    CHECK(run_loop_for(&loop.loop, 200ull * 1000000ull));
    reply = control_read_line(client);
    CHECK(reply.find("\"dinit_reply\":60") != std::string::npos);

    CHECK(control_send(client, "{\"req\":\"2b\",\"cmd\":\"signal\",\"name\":\"idle.service\",\"signal\":\"TERM\"}"));
    CHECK(run_loop_for(&loop.loop, 200ull * 1000000ull));
    reply = control_read_line(client);
    CHECK(reply.find("\"dinit_reply\":74") != std::string::npos);

    CHECK(control_send(client, "{\"req\":\"2c\",\"cmd\":\"pin\",\"name\":\"app.service\",\"state\":\"started\"}"));
    CHECK(run_loop_for(&loop.loop, 200ull * 1000000ull));
    reply = control_read_line(client);
    CHECK(reply.find("\"ok\":\"true\"") != std::string::npos);
    CHECK(control_send(client, "{\"req\":\"2d\",\"cmd\":\"stop\",\"name\":\"app.service\"}"));
    CHECK(run_loop_for(&loop.loop, 200ull * 1000000ull));
    reply = control_read_line(client);
    CHECK(reply.find("\"dinit_reply\":68") != std::string::npos);
    CHECK(control_send(client, "{\"req\":\"2e\",\"cmd\":\"unpin\",\"name\":\"app.service\"}"));
    CHECK(run_loop_for(&loop.loop, 200ull * 1000000ull));
    reply = control_read_line(client);
    CHECK(reply.find("\"ok\":\"true\"") != std::string::npos);

    CHECK(tree.write_unit("app.service",
                          "type = process\n"
                          "command = /bin/sleep 31\n"
                          "faro-exec-reload = /bin/touch " + marker + "\n"));
    CHECK(control_send(client, "{\"req\":\"2\",\"cmd\":\"reload\",\"name\":\"app.service\"}"));
    CHECK(run_loop_for(&loop.loop, 200ull * 1000000ull));
    reply = control_read_line(client);
    CHECK(reply.find("\"ok\":\"true\"") != std::string::npos);
    app = manager.index_of("app.service");
    CHECK(app >= 0);
    CHECK(manager.units()[static_cast<size_t>(app)].file.spec.exec_start.back() == "31");
    CHECK(manager.units()[static_cast<size_t>(app)].svc.state == FARO_STARTED);
    CHECK(manager.units()[static_cast<size_t>(app)].main_pid == app_pid);
    CHECK(!std::filesystem::exists(marker));

    int listener = control_connect(path);
    CHECK(listener >= 0);
    CHECK(control_send(listener, "{\"req\":\"3\",\"cmd\":\"listenenv\"}"));
    CHECK(run_loop_for(&loop.loop, 200ull * 1000000ull));
    reply = control_read_line(listener);
    CHECK(reply.find("\"dinit_reply\":50") != std::string::npos);

    CHECK(control_send(client, "{\"req\":\"4\",\"cmd\":\"setenv\",\"name\":\"FARO_TEST\",\"value\":\"yes\"}"));
    CHECK(run_loop_for(&loop.loop, 200ull * 1000000ull));
    reply = control_read_line(client);
    CHECK(reply.find("\"ok\":\"true\"") != std::string::npos);
    reply = control_read_line(listener);
    CHECK(reply.find("\"event\":\"env\"") != std::string::npos);
    CHECK(reply.find("\"op\":\"set\"") != std::string::npos);
    CHECK(reply.find("\"FARO_TEST\"") != std::string::npos);

    CHECK(control_send(client, "{\"req\":\"5\",\"cmd\":\"unsetenv\",\"name\":\"FARO_TEST\"}"));
    CHECK(run_loop_for(&loop.loop, 200ull * 1000000ull));
    reply = control_read_line(client);
    CHECK(reply.find("\"ok\":\"true\"") != std::string::npos);
    reply = control_read_line(listener);
    CHECK(reply.find("\"op\":\"unset\"") != std::string::npos);

    /* A listener may disappear between events; publishing further events
     * must not stall the control connection or break later replies. */
    (void)close(listener);
    CHECK(control_send(client, "{\"req\":\"6\",\"cmd\":\"setenv\",\"name\":\"FARO_AFTER\",\"value\":\"1\"}"));
    CHECK(run_loop_for(&loop.loop, 200ull * 1000000ull));
    reply = control_read_line(client);
    CHECK(reply.find("\"ok\":\"true\"") != std::string::npos);
    CHECK(control_send(client, "{\"req\":\"7\",\"cmd\":\"unsetenv\",\"name\":\"FARO_AFTER\"}"));
    CHECK(run_loop_for(&loop.loop, 200ull * 1000000ull));
    reply = control_read_line(client);
    CHECK(reply.find("\"ok\":\"true\"") != std::string::npos);

    (void)close(client);
    CHECK(manager.stop("app.service", err) == 0);
    int status = 0;
    CHECK(waitpid(app_pid, &status, 0) == app_pid);
    manager.handle_child(app_pid, status);
    return 0;
}

int test_control_reply_error_closes_connection()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));

    const std::string path = tree.path + "/control.sock";
    faro::Control control(&loop.loop, manager, path);
    CHECK(control.listen(err));

    int baseline = count_open_fds();
    int client = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(client >= 0);
    struct sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    std::snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path.c_str());
    CHECK(connect(client, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) == 0);
    CHECK(run_loop_for(&loop.loop, 20ull * 1000000ull));

    const char command[] = "{\"req\":\"1\",\"cmd\":\"ping\"}\n";
    CHECK(write(client, command, sizeof(command) - 1) ==
          static_cast<ssize_t>(sizeof(command) - 1));
    (void)shutdown(client, SHUT_RDWR);
    (void)close(client);

    CHECK(run_loop_for(&loop.loop, 200ull * 1000000ull));
    CHECK(count_open_fds() == baseline);
    return 0;
}

int test_suffixless_timer_lookup_and_enable()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("worker.service",
                          "type = process\n"
                          "command = /bin/true\n"
                          "restart = no\n"));
    CHECK(tree.write_unit("once.timer",
                          "type = timer\n"
                          "faro-unit = worker.service\n"
                          "faro-on-active = 3600\n"
                          "faro-accuracy-sec = 0\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));

    int timer_index = manager.index_of("once.timer");
    CHECK(timer_index >= 0);
    CHECK(manager.index_of("once") == timer_index);
    CHECK(manager.enable_unit("once", err) == 0);
    CHECK(manager.stop("once.timer", err) == 0);
    return 0;
}

int test_bgprocess_stop_ignores_stale_pid_file()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    const std::string pid_file = tree.path + "/daemon.pid";

    pid_t victim = fork();
    if (victim == 0) {
        execl("/bin/sleep", "sleep", "60", static_cast<char *>(nullptr));
        _exit(127);
    }
    CHECK(victim > 1);
    ChildGuard victim_guard{victim, false};
    {
        std::ofstream out(pid_file);
        CHECK(out.good());
        out << victim << "\n";
    }
    CHECK(tree.write_unit("daemon.service",
                          "type = bgprocess\n"
                          "command = /bin/sleep 60\n"
                          "pid-file = " + pid_file + "\n"
                          "restart = no\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("daemon.service", err) == 0);

    int index = manager.index_of("daemon.service");
    CHECK(index >= 0);
    pid_t launcher = manager.units()[static_cast<size_t>(index)].svc.pid;
    CHECK(launcher > 1);

    CHECK(manager.stop("daemon.service", err) == 0);
    int status = 0;
    pid_t waited;
    do {
        waited = waitpid(launcher, &status, 0);
    } while (waited < 0 && errno == EINTR);
    CHECK(waited == launcher);
    manager.handle_child(launcher, status);

    /* The stale pid-file named this unrelated child.  A correct stop path must
     * not signal it just because the launcher exited before publishing a pid. */
    int victim_status = 0;
    pid_t victim_rc = waitpid(victim, &victim_status, WNOHANG);
    CHECK(victim_rc == 0);
    CHECK(victim_guard.terminate_and_reap(SIGKILL, victim_status));
    return 0;
}

int test_unload_reindexes_live_child()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("a-removable.service",
                          "type = process\n"
                          "command = /bin/true\n"
                          "restart = no\n"));
    CHECK(tree.write_unit("z-keeper.service", kSleeper));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("z-keeper.service", err) == 0);

    int keeper = manager.index_of("z-keeper.service");
    CHECK(keeper >= 0);
    pid_t child = manager.units()[static_cast<size_t>(keeper)].svc.pid;
    CHECK(child > 1);
    ChildGuard guard{child, false};

    CHECK(manager.unload_unit("a-removable.service", err) == 0);
    int shifted = manager.index_of("z-keeper.service");
    CHECK(shifted >= 0);
    CHECK(shifted != keeper);

    int status = 0;
    CHECK(guard.terminate_and_reap(SIGTERM, status));
    manager.handle_child(child, status);

    const faro::Unit &u = manager.units()[static_cast<size_t>(shifted)];
    CHECK(u.svc.pid == 0);
    CHECK(u.svc.state == FARO_STOPPED);
    CHECK(u.svc.failed == 0);
    return 0;
}

int test_bgprocess_manual_stop_is_not_a_failure()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    const std::string pid_file = tree.path + "/daemon.pid";

    CHECK(tree.write_unit("bg.service",
                          "type = bgprocess\n"
                          "command = /bin/true\n"
                          "pid-file = " + pid_file + "\n"
                          "restart = always\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));

    int idx = manager.index_of("bg.service");
    CHECK(idx >= 0);
    /* Simulate a requested stop after the daemon has already disappeared.
     * The poll path must finish the stop, not mark the unit failed and restart
     * it against the explicit target. */
    faro::Unit &u = const_cast<faro::Unit &>(manager.units()[static_cast<size_t>(idx)]);
    u.svc.state = FARO_STARTED;
    u.svc.target = FARO_STOPPED;
    u.svc.pid = 2147483647;
    u.bg_start_ticks = 0;
    manager.handle_bg_poll(u.id);

    CHECK(u.svc.state == FARO_STOPPED);
    CHECK(u.svc.failed == 0);
    CHECK(u.svc.pid == 0);
    CHECK(u.svc.target == FARO_STOPPED);
    CHECK(!u.restart_pending);
    return 0;
}

int test_missing_hard_dependency_fails_start()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("broken.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "restart = always\n"
                          "depends-on = absent.service\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    int idx = manager.index_of("broken.service");
    CHECK(idx >= 0);
    CHECK(manager.start("broken.service", err) != 0);
    CHECK(err.find("missing required dependency: absent") != std::string::npos);
    const faro::Unit &u = manager.units()[static_cast<size_t>(idx)];
    CHECK(u.svc.state == FARO_STOPPED);
    CHECK(u.svc.failed == 1);
    CHECK(u.main_pid == 0);
    CHECK(!u.restart_pending);
    CHECK(u.restart_timer < 0);
    return 0;
}

int test_self_hard_dependency_is_a_cycle()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("self.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = self.service\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(!manager.load(err));
    CHECK(err.find("hard dependency cycle") != std::string::npos);
    return 0;
}

int test_scripted_start_exit_runs_stop_hooks()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    const std::string order = tree.path + "/order";
    CHECK(tree.write_unit("script.service",
                          "type = scripted\n"
                          "command = /bin/sleep 0.5\n"
                          "stop-command = /bin/sh -c 'echo stop >> " + order + "'\n"
                          "faro-exec-stop-post = /bin/sh -c 'echo post >> " + order + "'\n"
                          "stop-timeout = 2\n"
                          "restart = no\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("script.service", err) == 0);
    manager.advance();
    int idx = manager.index_of("script.service");
    CHECK(idx >= 0);
    CHECK(manager.units()[static_cast<size_t>(idx)].svc.state == FARO_STARTING);
    CHECK(manager.units()[static_cast<size_t>(idx)].stage == faro::Stage::Post);
    CHECK(manager.stop("script.service", err) == 0);

    bool stopped = false;
    for (int attempt = 0; attempt < 500 && !stopped; attempt++) {
        if (faro_loop_run_once(&loop.loop, 16) < 0) {
            break;
        }
        manager.on_sigchld();
        manager.advance();
        stopped = manager.units()[static_cast<size_t>(idx)].svc.state == FARO_STOPPED;
        if (!stopped) {
            usleep(2000);
        }
    }
    CHECK(stopped);

    std::ifstream in(order);
    std::string first, second;
    CHECK(static_cast<bool>(std::getline(in, first)));
    CHECK(static_cast<bool>(std::getline(in, second)));
    CHECK(first == "stop");
    CHECK(second == "post");
    std::string extra;
    CHECK(!std::getline(in, extra));
    return 0;
}

int test_stop_during_start_pre_skips_exec_stop()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    const std::string order = tree.path + "/order";
    CHECK(tree.write_unit("script.service",
                          "type = scripted\n"
                          "faro-exec-start-pre = /bin/sleep 5\n"
                          "command = /bin/sleep 5\n"
                          "stop-command = /bin/sh -c 'echo stop >> " + order + "'\n"
                          "faro-exec-stop-post = /bin/sh -c 'echo post >> " + order + "'\n"
                          "stop-timeout = 2\n"
                          "restart = no\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("script.service", err) == 0);
    int idx = manager.index_of("script.service");
    CHECK(idx >= 0);
    CHECK(manager.units()[static_cast<size_t>(idx)].stage == faro::Stage::Pre);
    CHECK(manager.units()[static_cast<size_t>(idx)].aux_pid > 0);
    CHECK(manager.stop("script.service", err) == 0);

    bool stopped = false;
    for (int attempt = 0; attempt < 500 && !stopped; attempt++) {
        if (faro_loop_run_once(&loop.loop, 16) < 0) {
            break;
        }
        manager.on_sigchld();
        manager.advance();
        stopped = manager.units()[static_cast<size_t>(idx)].svc.state == FARO_STOPPED;
        if (!stopped) {
            usleep(2000);
        }
    }
    CHECK(stopped);
    CHECK(manager.units()[static_cast<size_t>(idx)].svc.failed == 0);

    std::ifstream in(order);
    std::string line;
    bool saw_stop = false;
    bool saw_post = false;
    while (std::getline(in, line)) {
        if (line == "stop") {
            saw_stop = true;
        } else if (line == "post") {
            saw_post = true;
        }
    }
    CHECK(!saw_stop);
    CHECK(saw_post);
    return 0;
}

int test_stop_during_start_post_runs_exec_stop()
{
    if (access("/usr/bin/python3", X_OK) != 0) {
        return 0;
    }
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    const std::string order = tree.path + "/order";
    const std::string hook = tree.path + "/post.py";
    {
        std::ofstream out(hook);
        out << "import time\n"
               "time.sleep(5)\n";
        CHECK(out.good());
    }
    CHECK(chmod(hook.c_str(), 0755) == 0);
    CHECK(tree.write_unit("script.service",
                          "type = scripted\n"
                          "command = /bin/sh -c 'echo main >> " + order + "'\n"
                          "faro-exec-start-post = /usr/bin/python3 " + hook + "\n"
                          "stop-command = /bin/sh -c 'echo stop >> " + order + "'\n"
                          "faro-exec-stop-post = /bin/sh -c 'echo stoppost >> " + order + "'\n"
                          "stop-timeout = 2\n"
                          "restart = no\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("script.service", err) == 0);
    int idx = manager.index_of("script.service");
    CHECK(idx >= 0);

    bool post_running = false;
    for (int attempt = 0; attempt < 500 && !post_running; attempt++) {
        if (faro_loop_run_once(&loop.loop, 16) < 0) {
            break;
        }
        manager.on_sigchld();
        manager.advance();
        post_running = manager.units()[static_cast<size_t>(idx)].stage == faro::Stage::Post &&
                       manager.units()[static_cast<size_t>(idx)].aux_pid > 0 &&
                       manager.units()[static_cast<size_t>(idx)].main_pid == 0;
        if (!post_running) {
            usleep(2000);
        }
    }
    CHECK(post_running);
    CHECK(manager.stop("script.service", err) == 0);

    bool stopped = false;
    for (int attempt = 0; attempt < 500 && !stopped; attempt++) {
        if (faro_loop_run_once(&loop.loop, 16) < 0) {
            break;
        }
        manager.on_sigchld();
        manager.advance();
        stopped = manager.units()[static_cast<size_t>(idx)].svc.state == FARO_STOPPED;
        if (!stopped) {
            usleep(2000);
        }
    }
    CHECK(stopped);

    std::ifstream in(order);
    std::string first, second, third;
    CHECK(static_cast<bool>(std::getline(in, first)));
    CHECK(first == "main");
    CHECK(static_cast<bool>(std::getline(in, second)));
    CHECK(second == "stop");
    CHECK(static_cast<bool>(std::getline(in, third)));
    CHECK(third == "stoppost");
    std::string extra;
    CHECK(!std::getline(in, extra));
    return 0;
}

int test_reload_clears_missing_hard_dependency()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("app.service",
                          "type = process\n"
                          "command = /bin/sleep 2\n"
                          "restart = no\n"
                          "depends-on = ghost.service\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    int app = manager.index_of("app.service");
    CHECK(app >= 0);
    CHECK(manager.units()[static_cast<size_t>(app)].missing_reqs.size() == 1);
    CHECK(manager.start("app.service", err) != 0);
    CHECK(err.find("missing required dependency: ghost") != std::string::npos);

    CHECK(tree.write_unit("ghost.service",
                          "type = process\n"
                          "command = /bin/sleep 2\n"
                          "restart = no\n"));
    CHECK(manager.reload_one_unit("ghost.service", err) == 0);
    app = manager.index_of("app.service");
    CHECK(app >= 0);
    CHECK(manager.units()[static_cast<size_t>(app)].missing_reqs.empty());
    CHECK(manager.start("app.service", err) == 0);
    manager.advance();
    pid_t app_pid = manager.units()[static_cast<size_t>(app)].main_pid;
    int ghost = manager.index_of("ghost.service");
    CHECK(ghost >= 0);
    pid_t ghost_pid = manager.units()[static_cast<size_t>(ghost)].main_pid;
    CHECK(app_pid > 0 && ghost_pid > 0);

    CHECK(manager.stop("app.service", err) == 0);
    int status = 0;
    CHECK(waitpid(app_pid, &status, 0) == app_pid);
    manager.handle_child(app_pid, status);
    CHECK(manager.units()[static_cast<size_t>(app)].svc.state == FARO_STOPPED);
    CHECK(manager.stop("ghost.service", err) == 0);
    CHECK(waitpid(ghost_pid, &status, 0) == ghost_pid);
    manager.handle_child(ghost_pid, status);
    return 0;
}

int test_retired_main_does_not_outlive_new_main()
{
    if (access("/usr/bin/python3", X_OK) != 0) {
        return 0;  /* optional environment: skip without a Python 3 runtime */
    }
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    const std::string script = tree.path + "/swap.py";
    const std::string pid_file = tree.path + "/new.pid";
    {
        std::ofstream out(script);
        out << "#!/usr/bin/python3\n"
               "import os, socket, subprocess, sys, time\n"
               "b = subprocess.Popen(['/bin/sleep', '5'])\n"
               "open(sys.argv[1], 'w').write(str(b.pid))\n"
               "path = os.environ['NOTIFY_SOCKET']\n"
               "if path.startswith('@'):\n"
               "    path = '\\0' + path[1:]\n"
               "s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)\n"
               "s.sendto(('MAINPID=%d\\nREADY=1\\n' % b.pid).encode(), path)\n"
               "b.wait()\n"
               "time.sleep(30)\n";
        CHECK(out.good());
    }
    CHECK(chmod(script.c_str(), 0755) == 0);
    CHECK(tree.write_unit("swap.service",
                          "type = notify\n"
                          "command = /usr/bin/python3 " + script + " " + pid_file + "\n"
                          "start-timeout = 10\n"
                          "restart = no\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("swap.service", err) == 0);
    manager.advance();
    int idx = manager.index_of("swap.service");
    CHECK(idx >= 0);
    pid_t old_main = manager.units()[static_cast<size_t>(idx)].main_pid;
    CHECK(old_main > 0);
    ChildGuard guard{old_main, false};

    pid_t new_main = 0;
    for (int attempt = 0; attempt < 500 && new_main <= 0; attempt++) {
        if (faro_loop_run_once(&loop.loop, 16) < 0) {
            break;
        }
        manager.on_sigchld();
        manager.advance();
        pid_t candidate = manager.units()[static_cast<size_t>(idx)].main_pid;
        if (candidate != old_main) {
            new_main = candidate;
        }
        if (new_main <= 0) {
            usleep(2000);
        }
    }
    CHECK(new_main > 0);
    CHECK(manager.units()[static_cast<size_t>(idx)].svc.state == FARO_STARTED);

    /* B exits first while A (its parent) is still alive.  The manager sees
     * B's reaped status and must kill the retired A instead of publishing a
     * fully stopped unit while A survives. */
    (void)kill(new_main, SIGKILL);
    usleep(100000);
    manager.handle_child(new_main, 0);
    CHECK(!manager.finished());
    CHECK(manager.units()[static_cast<size_t>(idx)].svc.state == FARO_STOPPED);

    bool done = false;
    for (int attempt = 0; attempt < 500 && !done; attempt++) {
        if (faro_loop_run_once(&loop.loop, 16) < 0) {
            break;
        }
        manager.on_sigchld();
        manager.advance();
        done = manager.finished();
        if (!done) {
            usleep(2000);
        }
    }
    CHECK(done);
    guard.reaped = true;  /* reaped by the manager's SIGCHLD path */
    return 0;
}

int test_notify_bad_line_does_not_drop_readiness()
{
    if (access("/usr/bin/python3", X_OK) != 0) {
        return 0;  /* optional environment: skip without a Python 3 runtime */
    }
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    const std::string script = tree.path + "/notify.py";
    {
        std::ofstream out(script);
        out << "#!/usr/bin/python3\n"
               "import os, socket, time\n"
               "path = os.environ['NOTIFY_SOCKET']\n"
               "if path.startswith('@'):\n"
               "    path = '\\0' + path[1:]\n"
               "s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)\n"
               "s.sendto(b'MAINPID=garbage\\nREADY=1\\n', path)\n"
               "time.sleep(30)\n";
        CHECK(out.good());
    }
    CHECK(chmod(script.c_str(), 0755) == 0);
    CHECK(tree.write_unit("early.service",
                          "type = notify\n"
                          "command = " + script + "\n"
                          "start-timeout = 5\n"
                          "restart = no\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("early.service", err) == 0);
    int early = manager.index_of("early.service");
    CHECK(early >= 0);
    pid_t pid = manager.units()[static_cast<size_t>(early)].main_pid;
    CHECK(pid > 0);

    bool ready = false;
    for (int attempt = 0; attempt < 500 && !ready; attempt++) {
        if (faro_loop_run_once(&loop.loop, 16) < 0) {
            break;
        }
        manager.advance();
        ready = manager.units()[static_cast<size_t>(early)].svc.state == FARO_STARTED;
        if (!ready) {
            usleep(2000);
        }
    }
    if (!ready) {
        (void)kill(pid, SIGKILL);
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
        return 1;
    }

    CHECK(manager.stop("early.service", err) == 0);
    int status = 0;
    for (int attempt = 0; attempt < 200; attempt++) {
        pid_t got = waitpid(pid, &status, WNOHANG);
        if (got == pid) {
            break;
        }
        if (got < 0 && errno != EINTR) {
            return 1;
        }
        usleep(5000);
    }
    manager.handle_child(pid, status);
    manager.advance();
    CHECK(manager.units()[static_cast<size_t>(early)].svc.state == FARO_STOPPED);
    return 0;
}

int test_sigkill_is_failure()
{
    faro::ServiceSpec spec;

    spec.failure_conditions = faro::FailureConditions::ProcessFails;
    CHECK(faro::detail::exit_is_failure(spec, W_EXITCODE(0, SIGKILL)));
    CHECK(!faro::detail::exit_is_failure(spec, W_EXITCODE(0, SIGTERM)));
    spec.restart = faro::RestartPolicy::OnFailure;
    CHECK(faro::detail::restart_wanted(spec, true, W_EXITCODE(0, SIGKILL)));
    return 0;
}

int test_reload_rearms_running_timer()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("tick.timer",
                          "type = timer\n"
                          "faro-on-boot = 3600\n"
                          "faro-unit = worker.service\n"));
    CHECK(tree.write_unit("worker.service",
                          "type = scripted\n"
                          "command = /bin/true\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("tick.timer", err) == 0);
    int index = manager.index_of("tick.timer");
    CHECK(index >= 0);
    const faro::Unit &old_unit = manager.units()[static_cast<size_t>(index)];
    CHECK(old_unit.timer_id >= 0);
    const uint64_t old_next = old_unit.timer_next_ns;
    CHECK(old_next > faro_now_ns());

    /* A running timer must pick up the replacement schedule at reload, not
     * only after the old deadline fires. */
    CHECK(tree.write_unit("tick.timer",
                          "type = timer\n"
                          "faro-on-boot = 7200\n"
                          "faro-unit = worker.service\n"));
    CHECK(manager.reload(err));
    index = manager.index_of("tick.timer");
    CHECK(index >= 0);
    const faro::Unit &new_unit = manager.units()[static_cast<size_t>(index)];
    CHECK(new_unit.svc.state == FARO_STARTED);
    CHECK(new_unit.timer_id >= 0);
    CHECK(new_unit.timer_next_ns > old_next + 3000ull * 1000000000ull);

    CHECK(manager.stop("tick.timer", err) == 0);
    return 0;
}



int test_reload_preserves_on_unit_active_baseline()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("tick.timer",
                          "type = timer\n"
                          "faro-on-unit-active = 2\n"
                          "faro-unit = worker.service\n"));
    CHECK(tree.write_unit("worker.service",
                          "type = scripted\n"
                          "command = /bin/sleep 30\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("worker.service", err) == 0);
    CHECK(manager.start("tick.timer", err) == 0);
    int index = manager.index_of("tick.timer");
    CHECK(index >= 0);
    const uint64_t old_next = manager.units()[static_cast<size_t>(index)].timer_next_ns;
    CHECK(old_next > faro_now_ns());

    usleep(600 * 1000);
    CHECK(manager.reload(err));
    index = manager.index_of("tick.timer");
    CHECK(index >= 0);
    const faro::Unit &new_unit = manager.units()[static_cast<size_t>(index)];
    CHECK(new_unit.timer_next_ns > faro_now_ns());
    CHECK(new_unit.timer_next_ns < old_next + 200ull * 1000000ull);

    CHECK(manager.stop("tick.timer", err) == 0);
    index = manager.index_of("worker.service");
    CHECK(index >= 0);
    pid_t pid = manager.units()[static_cast<size_t>(index)].main_pid;
    CHECK(pid > 0);
    CHECK(manager.stop("worker.service", err) == 0);
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    manager.handle_child(pid, status);
    return 0;
}

int test_reload_preserves_on_unit_inactive_baseline()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("tick.timer",
                          "type = timer\n"
                          "faro-on-unit-inactive = 2\n"
                          "faro-remain-after-elapse = yes\n"
                          "faro-unit = worker.service\n"));
    CHECK(tree.write_unit("worker.service",
                          "type = scripted\n"
                          "command = /bin/sleep 30\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("worker.service", err) == 0);
    CHECK(manager.start("tick.timer", err) == 0);
    int index = manager.index_of("worker.service");
    CHECK(index >= 0);
    pid_t pid = manager.units()[static_cast<size_t>(index)].main_pid;
    CHECK(pid > 0);
    CHECK(manager.stop("worker.service", err) == 0);
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    manager.handle_child(pid, status);
    manager.advance_timers();

    index = manager.index_of("tick.timer");
    CHECK(index >= 0);
    const uint64_t old_next = manager.units()[static_cast<size_t>(index)].timer_next_ns;
    CHECK(old_next > faro_now_ns());

    usleep(600 * 1000);
    CHECK(manager.reload(err));
    index = manager.index_of("tick.timer");
    CHECK(index >= 0);
    const faro::Unit &new_unit = manager.units()[static_cast<size_t>(index)];
    CHECK(new_unit.timer_next_ns > faro_now_ns());
    CHECK(new_unit.timer_next_ns < old_next + 200ull * 1000000ull);

    CHECK(manager.stop("tick.timer", err) == 0);
    return 0;
}

int test_reload_preserves_on_active_baseline()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("tick.timer",
                          "type = timer\n"
                          "faro-on-active = 2\n"
                          "faro-unit = worker.service\n"));
    CHECK(tree.write_unit("worker.service",
                          "type = scripted\n"
                          "command = /bin/true\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("tick.timer", err) == 0);
    int index = manager.index_of("tick.timer");
    CHECK(index >= 0);
    const uint64_t started = manager.units()[static_cast<size_t>(index)].timer_started_ns;
    const uint64_t old_next = manager.units()[static_cast<size_t>(index)].timer_next_ns;
    CHECK(started != 0);
    CHECK(old_next > faro_now_ns());

    /* Simulate part of the activation interval elapsing.  Reload must keep
     * the original activation baseline, not restart the two-second clock. */
    usleep(800 * 1000);
    CHECK(manager.reload(err));

    index = manager.index_of("tick.timer");
    CHECK(index >= 0);
    const faro::Unit &new_unit = manager.units()[static_cast<size_t>(index)];
    CHECK(new_unit.timer_started_ns == started);
    CHECK(new_unit.timer_next_ns > faro_now_ns());
    CHECK(new_unit.timer_next_ns < old_next + 200ull * 1000000ull);

    CHECK(manager.stop("tick.timer", err) == 0);
    return 0;
}


int test_explicit_start_promotes_auto_pulled_unit()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("app.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = db.service\n"));
    CHECK(tree.write_unit("db.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("app.service", err) == 0);
    manager.advance();
    int db = manager.index_of("db.service");
    CHECK(db >= 0);
    CHECK(manager.units()[static_cast<size_t>(db)].auto_pulled);
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state != FARO_STOPPED);

    /* Starting an already-active, auto-pulled unit must turn it into an
     * explicit activation so it survives its dependent stopping. */
    CHECK(manager.start("db.service", err) == 0);
    CHECK(!manager.units()[static_cast<size_t>(db)].auto_pulled);
    manager.advance();

    int app = manager.index_of("app.service");
    CHECK(app >= 0);
    pid_t app_pid = manager.units()[static_cast<size_t>(app)].main_pid;
    CHECK(app_pid > 0);
    CHECK(manager.stop("app.service", err) == 0);
    int status = 0;
    CHECK(waitpid(app_pid, &status, 0) == app_pid);
    manager.handle_child(app_pid, status);
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STARTED);
    CHECK(!manager.units()[static_cast<size_t>(db)].auto_pulled);

    pid_t db_pid = manager.units()[static_cast<size_t>(db)].main_pid;
    CHECK(db_pid > 0);
    CHECK(manager.stop("db.service", err) == 0);
    CHECK(waitpid(db_pid, &status, 0) == db_pid);
    manager.handle_child(db_pid, status);
    return 0;
}



int test_wake_does_not_create_explicit_activation()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("app.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = db.service\n"));
    CHECK(tree.write_unit("db.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("app.service", err) == 0);
    manager.advance();
    int app = manager.index_of("app.service");
    int db = manager.index_of("db.service");
    CHECK(app >= 0 && db >= 0);
    CHECK(manager.units()[static_cast<size_t>(db)].auto_pulled);

    /* Wake on a running dependency activation must not take ownership. */
    CHECK(manager.start("db.service", err, false) == 0);
    CHECK(manager.units()[static_cast<size_t>(db)].auto_pulled);

    pid_t app_pid = manager.units()[static_cast<size_t>(app)].main_pid;
    CHECK(app_pid > 0);
    CHECK(manager.stop("app.service", err) == 0);
    int status = 0;
    CHECK(waitpid(app_pid, &status, 0) == app_pid);
    manager.handle_child(app_pid, status);
    pid_t db_pid = manager.units()[static_cast<size_t>(db)].main_pid;
    CHECK(db_pid > 0);
    CHECK(waitpid(db_pid, &status, 0) == db_pid);
    manager.handle_child(db_pid, status);
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STOPPED);

    /* A plain wake that really starts a unit is also non-explicit. */
    CHECK(manager.start("db.service", err, false) == 0);
    manager.advance();
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STARTED);
    CHECK(manager.units()[static_cast<size_t>(db)].auto_pulled);

    CHECK(manager.start("db.service", err) == 0);
    CHECK(!manager.units()[static_cast<size_t>(db)].auto_pulled);

    db_pid = manager.units()[static_cast<size_t>(db)].main_pid;
    CHECK(db_pid > 0);
    CHECK(manager.stop("db.service", err) == 0);
    CHECK(waitpid(db_pid, &status, 0) == db_pid);
    manager.handle_child(db_pid, status);
    return 0;
}

int test_start_during_stopping_replaces_old_instance()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("app.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "restart = no\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("app.service", err) == 0);
    manager.advance();
    int app = manager.index_of("app.service");
    CHECK(app >= 0);
    pid_t old_pid = manager.units()[static_cast<size_t>(app)].main_pid;
    CHECK(old_pid > 0);

    CHECK(manager.stop("app.service", err) == 0);
    CHECK(manager.units()[static_cast<size_t>(app)].svc.state == FARO_STOPPING);
    CHECK(manager.start("app.service", err) == 0);
    CHECK(manager.units()[static_cast<size_t>(app)].svc.target == FARO_STARTED);
    CHECK(manager.units()[static_cast<size_t>(app)].restart_after_stop);

    int status = 0;
    CHECK(waitpid(old_pid, &status, 0) == old_pid);
    manager.handle_child(old_pid, status);
    CHECK(manager.units()[static_cast<size_t>(app)].svc.state == FARO_STARTED);
    pid_t new_pid = manager.units()[static_cast<size_t>(app)].main_pid;
    CHECK(new_pid > 0);
    CHECK(new_pid != old_pid);

    CHECK(manager.stop("app.service", err) == 0);
    CHECK(waitpid(new_pid, &status, 0) == new_pid);
    manager.handle_child(new_pid, status);
    return 0;
}

int test_load_rejects_hard_dependency_cycle()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("a.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = b.service\n"));
    CHECK(tree.write_unit("b.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = a.service\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(!manager.load(err));
    CHECK(err.find("hard dependency cycle") != std::string::npos);
    CHECK(manager.start("a.service", err) != 0);
    CHECK(manager.units()[static_cast<size_t>(manager.index_of("a.service"))].svc.state ==
          FARO_STOPPED);
    return 0;
}

int test_target_stop_resumes_deferred_dependency()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("worker.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = app.target\n"));
    CHECK(tree.write_unit("app.target",
                          "depends-on = db.service\n"));
    CHECK(tree.write_unit("db.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("worker.service", err) == 0);
    manager.advance();
    int worker = manager.index_of("worker.service");
    int target = manager.index_of("app.target");
    int db = manager.index_of("db.service");
    CHECK(worker >= 0 && target >= 0 && db >= 0);
    pid_t worker_pid = manager.units()[static_cast<size_t>(worker)].main_pid;
    pid_t db_pid = manager.units()[static_cast<size_t>(db)].main_pid;
    CHECK(worker_pid > 0 && db_pid > 0);
    CHECK(manager.start("db.service", err) == 0);
    CHECK(!manager.units()[static_cast<size_t>(db)].auto_pulled);

    /* db waits for target, target waits for worker.  When target finally
     * stops it must notify the deferred dependency even though db is no
     * longer auto-pulled. */
    CHECK(manager.stop("db.service", err, true) == 0);
    CHECK(manager.units()[static_cast<size_t>(db)].stop_deferred);
    CHECK(manager.units()[static_cast<size_t>(target)].stop_deferred);

    int status = 0;
    CHECK(waitpid(worker_pid, &status, 0) == worker_pid);
    manager.handle_child(worker_pid, status);
    CHECK(manager.units()[static_cast<size_t>(target)].svc.state == FARO_STOPPED);
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STOPPING);

    CHECK(waitpid(db_pid, &status, 0) == db_pid);
    manager.handle_child(db_pid, status);
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STOPPED);
    return 0;
}

int test_start_cancels_deferred_dependency_stop()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("app.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = db.service\n"));
    CHECK(tree.write_unit("db.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("app.service", err) == 0);
    manager.advance();
    int app = manager.index_of("app.service");
    int db = manager.index_of("db.service");
    CHECK(app >= 0 && db >= 0);
    pid_t app_pid = manager.units()[static_cast<size_t>(app)].main_pid;
    pid_t db_pid = manager.units()[static_cast<size_t>(db)].main_pid;
    CHECK(app_pid > 0 && db_pid > 0);

    CHECK(manager.stop("db.service", err, true) == 0);
    CHECK(manager.units()[static_cast<size_t>(db)].stop_deferred);
    CHECK(manager.units()[static_cast<size_t>(db)].svc.target == FARO_STOPPED);

    /* Make the dependent stop in progress.  The operator's explicit start
     * must still win: a live/stopping dependent no longer justifies
     * withholding the start. */
    CHECK(manager.stop("app.service", err) == 0);
    CHECK(manager.units()[static_cast<size_t>(app)].svc.state == FARO_STOPPING);
    CHECK(manager.start("db.service", err) == 0);
    CHECK(!manager.units()[static_cast<size_t>(db)].stop_deferred);
    CHECK(manager.units()[static_cast<size_t>(db)].svc.target == FARO_STARTED);
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STARTED);

    int status = 0;
    CHECK(waitpid(app_pid, &status, 0) == app_pid);
    manager.handle_child(app_pid, status);
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STARTED);

    CHECK(manager.stop("db.service", err, true) == 0);
    CHECK(waitpid(db_pid, &status, 0) == db_pid);
    manager.handle_child(db_pid, status);
    return 0;
}

int test_restart_refuses_active_hard_dependent()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("app.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = db.service\n"));
    CHECK(tree.write_unit("db.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("app.service", err) == 0);
    manager.advance();
    int app = manager.index_of("app.service");
    int db = manager.index_of("db.service");
    CHECK(app >= 0 && db >= 0);
    pid_t app_pid = manager.units()[static_cast<size_t>(app)].main_pid;
    pid_t db_pid = manager.units()[static_cast<size_t>(db)].main_pid;
    CHECK(app_pid > 0 && db_pid > 0);

    CHECK(manager.restart_service("db.service", err) != 0);
    CHECK(err.find("--force") != std::string::npos);
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STARTED);
    CHECK(manager.units()[static_cast<size_t>(app)].svc.state == FARO_STARTED);

    CHECK(manager.stop("app.service", err) == 0);
    int status = 0;
    CHECK(waitpid(app_pid, &status, 0) == app_pid);
    manager.handle_child(app_pid, status);
    CHECK(waitpid(db_pid, &status, 0) == db_pid);
    manager.handle_child(db_pid, status);
    return 0;
}

int test_pin_started_dependent_blocks_force_restart()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("app.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = db.service\n"));
    CHECK(tree.write_unit("db.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("app.service", err) == 0);
    manager.advance();
    int app = manager.index_of("app.service");
    int db = manager.index_of("db.service");
    CHECK(app >= 0 && db >= 0);
    pid_t app_pid = manager.units()[static_cast<size_t>(app)].main_pid;
    pid_t db_pid = manager.units()[static_cast<size_t>(db)].main_pid;
    CHECK(app_pid > 0 && db_pid > 0);

    manager.set_pinned(app, true);
    CHECK(manager.units()[static_cast<size_t>(app)].svc.pinned == 2);
    CHECK(manager.restart_service("db.service", err, true) != 0);
    CHECK(err.find("pinned-started") != std::string::npos);
    CHECK(manager.stop("db.service", err, true) != 0);
    CHECK(err.find("pinned-started") != std::string::npos);
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STARTED);
    CHECK(manager.units()[static_cast<size_t>(app)].svc.state == FARO_STARTED);

    manager.set_pinned(app, false);
    CHECK(manager.stop("app.service", err) == 0);
    int status = 0;
    CHECK(waitpid(app_pid, &status, 0) == app_pid);
    manager.handle_child(app_pid, status);
    CHECK(waitpid(db_pid, &status, 0) == db_pid);
    manager.handle_child(db_pid, status);
    return 0;
}

int test_force_restart_restarts_hard_dependents()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("app.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = db.service\n"));
    CHECK(tree.write_unit("db.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "smooth-recovery = yes\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("app.service", err) == 0);
    manager.advance();
    int app = manager.index_of("app.service");
    int db = manager.index_of("db.service");
    CHECK(app >= 0 && db >= 0);
    pid_t app_pid = manager.units()[static_cast<size_t>(app)].main_pid;
    pid_t db_pid = manager.units()[static_cast<size_t>(db)].main_pid;
    CHECK(app_pid > 0 && db_pid > 0);

    CHECK(manager.restart_service("db.service", err, true) == 0);
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STARTED);
    CHECK(manager.units()[static_cast<size_t>(db)].svc.target == FARO_STOPPED);
    CHECK(kill(db_pid, 0) == 0);
    CHECK(manager.units()[static_cast<size_t>(app)].svc.state == FARO_STOPPING);

    int status = 0;
    CHECK(waitpid(app_pid, &status, 0) == app_pid);
    manager.handle_child(app_pid, status);
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STOPPING);
    CHECK(waitpid(db_pid, &status, 0) == db_pid);
    manager.handle_child(db_pid, status);
    manager.advance();
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STARTED);
    CHECK(manager.units()[static_cast<size_t>(app)].svc.state == FARO_STARTED);
    pid_t new_db_pid = manager.units()[static_cast<size_t>(db)].main_pid;
    pid_t new_app_pid = manager.units()[static_cast<size_t>(app)].main_pid;
    CHECK(new_db_pid > 0 && new_db_pid != db_pid);
    CHECK(new_app_pid > 0 && new_app_pid != app_pid);

    CHECK(manager.stop("app.service", err) == 0);
    CHECK(waitpid(new_app_pid, &status, 0) == new_app_pid);
    manager.handle_child(new_app_pid, status);
    CHECK(waitpid(new_db_pid, &status, 0) == new_db_pid);
    manager.handle_child(new_db_pid, status);
    return 0;
}

int test_force_restart_waits_for_multiple_hard_dependents()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("app1.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = db.service\n"));
    CHECK(tree.write_unit("app2.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = db.service\n"));
    CHECK(tree.write_unit("db.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("app1.service", err) == 0);
    manager.advance();
    CHECK(manager.start("app2.service", err) == 0);
    manager.advance();
    int app1 = manager.index_of("app1.service");
    int app2 = manager.index_of("app2.service");
    int db = manager.index_of("db.service");
    CHECK(app1 >= 0 && app2 >= 0 && db >= 0);
    pid_t app1_pid = manager.units()[static_cast<size_t>(app1)].main_pid;
    pid_t app2_pid = manager.units()[static_cast<size_t>(app2)].main_pid;
    pid_t db_pid = manager.units()[static_cast<size_t>(db)].main_pid;
    CHECK(app1_pid > 0 && app2_pid > 0 && db_pid > 0);

    CHECK(manager.restart_service("db.service", err, true) == 0);
    CHECK(manager.units()[static_cast<size_t>(app1)].svc.state == FARO_STOPPING);
    CHECK(manager.units()[static_cast<size_t>(app2)].svc.state == FARO_STOPPING);
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STARTED);
    CHECK(kill(db_pid, 0) == 0);

    int status = 0;
    CHECK(waitpid(app1_pid, &status, 0) == app1_pid);
    manager.handle_child(app1_pid, status);
    /* app2 is still alive, so db must not be signalled yet. */
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STARTED);
    CHECK(kill(db_pid, 0) == 0);
    CHECK(waitpid(app2_pid, &status, 0) == app2_pid);
    manager.handle_child(app2_pid, status);
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STOPPING);
    CHECK(waitpid(db_pid, &status, 0) == db_pid);
    manager.handle_child(db_pid, status);
    manager.advance();
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STARTED);
    CHECK(manager.units()[static_cast<size_t>(app1)].svc.state == FARO_STARTED);
    CHECK(manager.units()[static_cast<size_t>(app2)].svc.state == FARO_STARTED);
    pid_t new_db = manager.units()[static_cast<size_t>(db)].main_pid;
    pid_t new_app1 = manager.units()[static_cast<size_t>(app1)].main_pid;
    pid_t new_app2 = manager.units()[static_cast<size_t>(app2)].main_pid;
    CHECK(new_db > 0 && new_db != db_pid);
    CHECK(new_app1 > 0 && new_app1 != app1_pid);
    CHECK(new_app2 > 0 && new_app2 != app2_pid);

    CHECK(manager.stop("app1.service", err) == 0);
    CHECK(waitpid(new_app1, &status, 0) == new_app1);
    manager.handle_child(new_app1, status);
    CHECK(manager.stop("app2.service", err) == 0);
    CHECK(waitpid(new_app2, &status, 0) == new_app2);
    manager.handle_child(new_app2, status);
    CHECK(waitpid(new_db, &status, 0) == new_db);
    manager.handle_child(new_db, status);
    return 0;
}

int test_pin_middle_of_diamond_blocks_force_restart()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("db.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));
    CHECK(tree.write_unit("a.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = db.service\n"));
    CHECK(tree.write_unit("b.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = db.service\n"));
    CHECK(tree.write_unit("top.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = a.service\n"
                          "depends-on = b.service\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("top.service", err) == 0);
    manager.advance();
    int db = manager.index_of("db.service");
    int a = manager.index_of("a.service");
    int b = manager.index_of("b.service");
    int top = manager.index_of("top.service");
    CHECK(db >= 0 && a >= 0 && b >= 0 && top >= 0);
    pid_t db_pid = manager.units()[static_cast<size_t>(db)].main_pid;
    pid_t a_pid = manager.units()[static_cast<size_t>(a)].main_pid;
    pid_t b_pid = manager.units()[static_cast<size_t>(b)].main_pid;
    pid_t top_pid = manager.units()[static_cast<size_t>(top)].main_pid;
    CHECK(db_pid > 0 && a_pid > 0 && b_pid > 0 && top_pid > 0);

    manager.set_pinned(a, true);
    CHECK(manager.restart_service("db.service", err, true) != 0);
    CHECK(err.find("pinned-started") != std::string::npos);
    CHECK(manager.stop("db.service", err, true) != 0);
    CHECK(err.find("pinned-started") != std::string::npos);
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STARTED);
    CHECK(manager.units()[static_cast<size_t>(a)].svc.state == FARO_STARTED);
    CHECK(manager.units()[static_cast<size_t>(b)].svc.state == FARO_STARTED);
    CHECK(manager.units()[static_cast<size_t>(top)].svc.state == FARO_STARTED);
    CHECK(kill(db_pid, 0) == 0 && kill(a_pid, 0) == 0 &&
          kill(b_pid, 0) == 0 && kill(top_pid, 0) == 0);

    manager.set_pinned(a, false);
    CHECK(manager.stop("top.service", err) == 0);
    int status = 0;
    CHECK(waitpid(top_pid, &status, 0) == top_pid);
    manager.handle_child(top_pid, status);
    CHECK(waitpid(a_pid, &status, 0) == a_pid);
    manager.handle_child(a_pid, status);
    CHECK(waitpid(b_pid, &status, 0) == b_pid);
    manager.handle_child(b_pid, status);
    CHECK(waitpid(db_pid, &status, 0) == db_pid);
    manager.handle_child(db_pid, status);
    return 0;
}

int test_runtime_add_dep_rejects_cycle()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("a.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = b.service\n"));
    CHECK(tree.write_unit("b.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    int a = manager.index_of("a.service");
    int b = manager.index_of("b.service");
    CHECK(a >= 0 && b >= 0);
    size_t before = manager.units()[static_cast<size_t>(b)].reqs.size();
    CHECK(manager.add_dep(b, "requires", "a.service", err) != 0);
    CHECK(err.find("cycle") != std::string::npos);
    CHECK(manager.units()[static_cast<size_t>(b)].reqs.size() == before);
    CHECK(std::find(manager.units()[static_cast<size_t>(b)].reqs.begin(),
                    manager.units()[static_cast<size_t>(b)].reqs.end(), a) ==
          manager.units()[static_cast<size_t>(b)].reqs.end());
    return 0;
}

int test_runtime_dep_edit_aligns_with_dinit_states()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("a.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = b.service\n"));
    CHECK(tree.write_unit("b.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));
    CHECK(tree.write_unit("c.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = a.service\n"));
    CHECK(tree.write_unit("d.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    int a = manager.index_of("a.service");
    int b = manager.index_of("b.service");
    int c = manager.index_of("c.service");
    int d = manager.index_of("d.service");
    CHECK(a >= 0 && b >= 0 && c >= 0 && d >= 0);
    CHECK(manager.start("a.service", err) == 0);
    manager.advance();
    pid_t apid = manager.units()[static_cast<size_t>(a)].main_pid;
    pid_t bpid = manager.units()[static_cast<size_t>(b)].main_pid;
    CHECK(apid > 0 && bpid > 0);

    /* dinit allows editing a running dependent.  Removing the last hard edge
     * releases b even though a itself keeps running. */
    CHECK(manager.rm_dep(a, "requires", "b.service", err) == 0);
    int status = 0;
    CHECK(waitpid(bpid, &status, 0) == bpid);
    manager.handle_child(bpid, status);
    CHECK(manager.units()[static_cast<size_t>(b)].svc.state == FARO_STOPPED);
    CHECK(manager.units()[static_cast<size_t>(a)].svc.state == FARO_STARTED);
    CHECK(manager.units()[static_cast<size_t>(a)].main_pid == apid);

    /* A running dependent cannot gain a hard dependency that is stopped. */
    CHECK(manager.add_dep(a, "requires", "c.service", err) != 0);
    CHECK(err.find("not started") != std::string::npos);
    CHECK(manager.units()[static_cast<size_t>(a)].svc.state == FARO_STARTED);

    /* dinit cycle-checks every dependency type, including a milestone that
     * would close a loop through c's hard edge back to a. */
    CHECK(manager.add_dep(a, "milestone", "c.service", err) != 0);
    CHECK(err.find("hard dependency cycle") != std::string::npos);

    /* waits-for is dinit's name for a soft edge and needs no state match. */
    CHECK(manager.add_dep(a, "waits-for", "c.service", err) == 0);
    CHECK(manager.units()[static_cast<size_t>(c)].svc.state == FARO_STOPPED);
    CHECK(manager.rm_dep(a, "waits-for", "c.service", err) == 0);

    /* dinit refuses to remove an edge that is not present. */
    CHECK(manager.rm_dep(a, "wants", "c.service", err) != 0);
    CHECK(err.find("dependency not found") != std::string::npos);

    /* It can gain one that is already started, matching dinit's state rule. */
    CHECK(manager.start("d.service", err) == 0);
    manager.advance();
    pid_t dpid = manager.units()[static_cast<size_t>(d)].main_pid;
    CHECK(dpid > 0);
    CHECK(manager.add_dep(a, "need", "d.service", err) == 0);
    CHECK(manager.units()[static_cast<size_t>(a)].svc.state == FARO_STARTED);

    CHECK(manager.stop("a.service", err) == 0);
    CHECK(waitpid(apid, &status, 0) == apid);
    manager.handle_child(apid, status);
    CHECK(manager.stop("d.service", err) == 0);
    CHECK(waitpid(dpid, &status, 0) == dpid);
    manager.handle_child(dpid, status);
    return 0;
}

int test_dependency_failure_applies_dependent_restart_policy()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("app.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = db.service\n"
                          "restart = always\n"));
    CHECK(tree.write_unit("db.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("app.service", err) == 0);
    manager.advance();
    int app = manager.index_of("app.service");
    int db = manager.index_of("db.service");
    CHECK(app >= 0 && db >= 0);
    CHECK(manager.units()[static_cast<size_t>(app)].svc.state == FARO_STARTED);
    pid_t app_pid = manager.units()[static_cast<size_t>(app)].main_pid;
    pid_t db_pid = manager.units()[static_cast<size_t>(db)].main_pid;
    CHECK(app_pid > 0 && db_pid > 0);

    /* A hard dependency dying is a failure even though it was never told to
     * stop; the dependent must apply its own restart policy. */
    CHECK(kill(db_pid, SIGKILL) == 0);
    int status = 0;
    CHECK(waitpid(db_pid, &status, 0) == db_pid);
    manager.handle_child(db_pid, status);
    manager.advance();
    CHECK(manager.units()[static_cast<size_t>(app)].restart_count > 0);

    /* The restart path stops the old process before any replacement.  Reap it
     * and stop the replacement so the test leaves no timer or child behind. */
    CHECK(waitpid(app_pid, &status, 0) == app_pid);
    manager.handle_child(app_pid, status);
    manager.advance();
    app_pid = manager.units()[static_cast<size_t>(app)].main_pid;
    if (app_pid > 0) {
        CHECK(manager.stop("app.service", err) == 0);
        CHECK(waitpid(app_pid, &status, 0) == app_pid);
        manager.handle_child(app_pid, status);
    }
    return 0;
}

int test_pin_started_failure_removes_pin()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("early.service",
                          "type = notify\n"
                          "command = /bin/sleep 0.05\n"
                          "restart = always\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("early.service", err) == 0);
    int early = manager.index_of("early.service");
    CHECK(early >= 0);
    CHECK(manager.units()[static_cast<size_t>(early)].svc.state == FARO_STARTING);
    pid_t pid = manager.units()[static_cast<size_t>(early)].main_pid;
    CHECK(pid > 0);
    CHECK(manager.pin_unit(early, 2, err) == 0);
    CHECK(manager.units()[static_cast<size_t>(early)].svc.pinned == 2);

    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    manager.handle_child(pid, status);
    CHECK(manager.units()[static_cast<size_t>(early)].svc.pinned == 0);
    CHECK(manager.units()[static_cast<size_t>(early)].svc.state == FARO_STOPPED);
    CHECK(manager.units()[static_cast<size_t>(early)].svc.failed != 0);
    /* Removing the pin resolves the protected subtree; do not also arm an
     * automatic retry in the same failure path. */
    CHECK(!manager.units()[static_cast<size_t>(early)].restart_pending);
    CHECK(manager.units()[static_cast<size_t>(early)].restart_timer < 0);
    CHECK(manager.units()[static_cast<size_t>(early)].restart_count == 0);
    return 0;
}

int test_pin_started_takes_effect_while_stopping()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("worker.service", kSleeper));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("worker.service", err) == 0);
    manager.advance();
    int worker = manager.index_of("worker.service");
    CHECK(worker >= 0);
    pid_t pid = manager.units()[static_cast<size_t>(worker)].main_pid;
    CHECK(manager.stop("worker.service", err) == 0);
    CHECK(manager.units()[static_cast<size_t>(worker)].svc.state == FARO_STOPPING);

    CHECK(manager.pin_unit(worker, 2, err) == 0);
    CHECK(manager.units()[static_cast<size_t>(worker)].svc.pinned == 2);
    CHECK(manager.units()[static_cast<size_t>(worker)].svc.target == FARO_STARTED);

    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    manager.handle_child(pid, status);
    manager.advance();
    CHECK(manager.units()[static_cast<size_t>(worker)].svc.state == FARO_STARTED);
    pid = manager.units()[static_cast<size_t>(worker)].main_pid;
    CHECK(pid > 0);
    manager.set_pinned(worker, false);
    CHECK(manager.stop("worker.service", err) == 0);
    CHECK(waitpid(pid, &status, 0) == pid);
    manager.handle_child(pid, status);
    return 0;
}

int test_restart_requires_started_state()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("worker.service", kSleeper));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    int worker = manager.index_of("worker.service");
    CHECK(worker >= 0);
    CHECK(manager.units()[static_cast<size_t>(worker)].svc.state == FARO_STOPPED);
    CHECK(manager.restart_service("worker.service", err) != 0);
    CHECK(err.find("not started") != std::string::npos);
    CHECK(manager.units()[static_cast<size_t>(worker)].svc.state == FARO_STOPPED);

    CHECK(manager.start("worker.service", err) == 0);
    manager.advance();
    CHECK(manager.restart_service("worker.service", err) == 0);
    CHECK(manager.units()[static_cast<size_t>(worker)].svc.state == FARO_STOPPING);
    pid_t pid = manager.units()[static_cast<size_t>(worker)].main_pid;
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    manager.handle_child(pid, status);
    manager.advance();
    pid = manager.units()[static_cast<size_t>(worker)].main_pid;
    CHECK(pid > 0);
    CHECK(manager.stop("worker.service", err) == 0);
    CHECK(waitpid(pid, &status, 0) == pid);
    manager.handle_child(pid, status);
    return 0;
}

int test_pin_started_keeps_service_running()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("worker.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("worker.service", err) == 0);
    manager.advance();
    int worker = manager.index_of("worker.service");
    CHECK(worker >= 0);
    pid_t pid = manager.units()[static_cast<size_t>(worker)].main_pid;
    CHECK(pid > 0);

    manager.set_pinned(worker, true);
    CHECK(manager.units()[static_cast<size_t>(worker)].svc.pinned == 2);
    CHECK(manager.units()[static_cast<size_t>(worker)].svc.state == FARO_STARTED);
    CHECK(manager.stop("worker.service", err) != 0);
    CHECK(err.find("pinned-started") != std::string::npos);
    CHECK(manager.units()[static_cast<size_t>(worker)].svc.state == FARO_STARTED);
    CHECK(!manager.units()[static_cast<size_t>(worker)].auto_pulled);

    /* release, not stop, is the path that drops explicit activation while the
     * start pin keeps the process running. */
    CHECK(manager.release_unit("worker.service", err) == 0);
    CHECK(manager.units()[static_cast<size_t>(worker)].auto_pulled);
    manager.set_pinned(worker, false);
    CHECK(manager.units()[static_cast<size_t>(worker)].svc.pinned == 0);
    CHECK(manager.units()[static_cast<size_t>(worker)].svc.state == FARO_STOPPING);

    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    manager.handle_child(pid, status);
    CHECK(manager.units()[static_cast<size_t>(worker)].svc.state == FARO_STOPPED);

    manager.set_pinned(worker, true);
    CHECK(manager.units()[static_cast<size_t>(worker)].svc.pinned == 1);
    CHECK(manager.start("worker.service", err) != 0);
    CHECK(err.find("pinned-stopped") != std::string::npos);
    CHECK(manager.units()[static_cast<size_t>(worker)].svc.state == FARO_STOPPED);
    manager.set_pinned(worker, false);
    return 0;
}

int test_start_under_start_pin_starts_service()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("worker.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    int worker = manager.index_of("worker.service");
    CHECK(worker >= 0);

    /* dinit's start() only refuses pinned_stopped; a start pin may be set
     * before the service is requested to start. */
    CHECK(manager.pin_unit(worker, 2, err) == 0);
    CHECK(manager.units()[static_cast<size_t>(worker)].svc.pinned == 2);
    CHECK(manager.start("worker.service", err) == 0);
    manager.advance();
    CHECK(manager.units()[static_cast<size_t>(worker)].svc.state == FARO_STARTED);
    pid_t pid = manager.units()[static_cast<size_t>(worker)].main_pid;
    CHECK(pid > 0);
    CHECK(manager.stop("worker.service", err) != 0);
    CHECK(err.find("pinned-started") != std::string::npos);

    manager.set_pinned(worker, false);
    CHECK(manager.units()[static_cast<size_t>(worker)].svc.state == FARO_STARTED);
    CHECK(manager.stop("worker.service", err) == 0);
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    manager.handle_child(pid, status);
    return 0;
}

int test_start_pin_propagates_through_hard_dependencies()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("a.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = b.service\n"));
    CHECK(tree.write_unit("b.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = c.service\n"));
    CHECK(tree.write_unit("c.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    int a = manager.index_of("a.service");
    int b = manager.index_of("b.service");
    int c = manager.index_of("c.service");
    CHECK(a >= 0 && b >= 0 && c >= 0);
    CHECK(manager.start("a.service", err) == 0);
    manager.advance();
    pid_t apid = manager.units()[static_cast<size_t>(a)].main_pid;
    pid_t bpid = manager.units()[static_cast<size_t>(b)].main_pid;
    pid_t cpid = manager.units()[static_cast<size_t>(c)].main_pid;
    CHECK(apid > 0 && bpid > 0 && cpid > 0);

    /* dinit pin_start marks every hard dependency dept-pinned, recursively. */
    CHECK(manager.pin_unit(a, 2, err) == 0);
    CHECK(manager.units()[static_cast<size_t>(a)].dept_pinned_started == false);
    CHECK(manager.units()[static_cast<size_t>(b)].dept_pinned_started);
    CHECK(manager.units()[static_cast<size_t>(c)].dept_pinned_started);
    CHECK(manager.stop("b.service", err) != 0);
    CHECK(err.find("pinned-started") != std::string::npos);
    CHECK(manager.stop("c.service", err, true) != 0);
    CHECK(err.find("pinned-started") != std::string::npos);
    CHECK(manager.units()[static_cast<size_t>(b)].svc.state == FARO_STARTED);
    CHECK(manager.units()[static_cast<size_t>(c)].svc.state == FARO_STARTED);

    CHECK(manager.pin_unit(a, 0, err) != 0);
    manager.set_pinned(a, false);
    CHECK(!manager.units()[static_cast<size_t>(b)].dept_pinned_started);
    CHECK(!manager.units()[static_cast<size_t>(c)].dept_pinned_started);

    CHECK(manager.stop("a.service", err) == 0);
    int status = 0;
    CHECK(waitpid(apid, &status, 0) == apid);
    manager.handle_child(apid, status);
    CHECK(waitpid(bpid, &status, 0) == bpid);
    manager.handle_child(bpid, status);
    CHECK(waitpid(cpid, &status, 0) == cpid);
    manager.handle_child(cpid, status);
    return 0;
}

int test_named_reload_recomputes_pin_propagation()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("top.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = old.service\n"));
    CHECK(tree.write_unit("old.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));
    CHECK(tree.write_unit("new.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("top.service", err) == 0);
    manager.advance();
    int top = manager.index_of("top.service");
    int old = manager.index_of("old.service");
    int fresh = manager.index_of("new.service");
    CHECK(top >= 0 && old >= 0 && fresh >= 0);
    CHECK(manager.pin_unit(top, FARO_PIN_STARTED, err) == 0);
    CHECK(manager.units()[static_cast<size_t>(old)].dept_pinned_started);
    CHECK(!manager.units()[static_cast<size_t>(fresh)].dept_pinned_started);

    const pid_t top_pid = manager.units()[static_cast<size_t>(top)].main_pid;
    CHECK(tree.write_unit("top.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = new.service\n"));
    CHECK(manager.reload_one_unit("top.service", err) == 0);
    manager.advance();
    top = manager.index_of("top.service");
    old = manager.index_of("old.service");
    fresh = manager.index_of("new.service");
    CHECK(manager.units()[static_cast<size_t>(top)].main_pid == top_pid);
    CHECK(manager.units()[static_cast<size_t>(top)].svc.state == FARO_STARTED);
    CHECK(!manager.units()[static_cast<size_t>(old)].dept_pinned_started);
    CHECK(manager.units()[static_cast<size_t>(fresh)].dept_pinned_started);
    CHECK(manager.start("new.service", err) == 0);
    manager.advance();
    fresh = manager.index_of("new.service");
    CHECK(manager.units()[static_cast<size_t>(fresh)].svc.state == FARO_STARTED);
    CHECK(manager.stop("new.service", err) != 0);
    CHECK(err.find("pinned-started") != std::string::npos);

    manager.set_pinned(top, false);
    CHECK(!manager.units()[static_cast<size_t>(fresh)].dept_pinned_started);
    CHECK(manager.stop("new.service", err, true) == 0);
    CHECK(manager.stop("old.service", err, true) == 0);
    CHECK(manager.stop("top.service", err, true) == 0);
    int status = 0;
    for (int idx : {top, old, fresh}) {
        pid_t pid = manager.units()[static_cast<size_t>(idx)].main_pid;
        if (pid > 0) {
            CHECK(waitpid(pid, &status, 0) == pid);
            manager.handle_child(pid, status);
        }
    }
    return 0;
}

int test_named_reload_recursive_template_dependencies()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("svc.service",
                          "type = process\n"
                          "command = /bin/sleep $1\n"));
    CHECK(tree.write_unit("child.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = grand@$1.service\n"));
    CHECK(tree.write_unit("grand.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("svc@one", err) == 0);
    manager.advance();
    int svc = manager.index_of("svc@one");
    CHECK(svc >= 0);
    pid_t svc_pid = manager.units()[static_cast<size_t>(svc)].main_pid;
    CHECK(svc_pid > 0);
    CHECK(manager.index_of("child@one") < 0);
    CHECK(manager.index_of("grand@one") < 0);

    CHECK(tree.write_unit("svc.service",
                          "type = process\n"
                          "command = /bin/sleep $1\n"
                          "depends-on = child@$1.service\n"));
    CHECK(manager.reload_one_unit("svc@one", err) == 0);
    svc = manager.index_of("svc@one");
    CHECK(manager.units()[static_cast<size_t>(svc)].main_pid == svc_pid);
    CHECK(manager.units()[static_cast<size_t>(svc)].svc.state == FARO_STARTED);
    CHECK(manager.index_of("child@one") >= 0);
    CHECK(manager.index_of("grand@one") >= 0);
    CHECK(manager.units()[static_cast<size_t>(manager.index_of("grand@one"))]
              .file.spec.exec_start.back() == "30");

    CHECK(manager.stop("svc@one", err, true) == 0);
    int status = 0;
    CHECK(waitpid(svc_pid, &status, 0) == svc_pid);
    manager.handle_child(svc_pid, status);
    for (const char *name : {"child@one", "grand@one"}) {
        int idx = manager.index_of(name);
        if (idx >= 0) {
            pid_t pid = manager.units()[static_cast<size_t>(idx)].main_pid;
            if (pid > 0) {
                CHECK(waitpid(pid, &status, 0) == pid);
                manager.handle_child(pid, status);
            }
        }
    }
    return 0;
}

int test_pinned_stopped_dependency_blocks_dependent_start()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("db.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));
    CHECK(tree.write_unit("app.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = db.service\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    int db = manager.index_of("db.service");
    int app = manager.index_of("app.service");
    CHECK(db >= 0 && app >= 0);
    manager.set_pinned(db, true);
    CHECK(manager.units()[static_cast<size_t>(db)].svc.pinned == 1);

    /* Pulling db in as a hard dependency must not bypass its stop pin. */
    CHECK(manager.start("app.service", err) == 0);
    manager.advance();
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STOPPED);
    CHECK(manager.units()[static_cast<size_t>(db)].svc.pid == 0);
    CHECK(manager.units()[static_cast<size_t>(app)].svc.state == FARO_STOPPED);
    CHECK(manager.units()[static_cast<size_t>(app)].svc.pid == 0);

    manager.set_pinned(db, false);
    manager.advance();
    manager.advance();
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STARTED);
    CHECK(manager.units()[static_cast<size_t>(app)].svc.state == FARO_STARTED);
    pid_t app_pid = manager.units()[static_cast<size_t>(app)].main_pid;
    pid_t db_pid = manager.units()[static_cast<size_t>(db)].main_pid;
    CHECK(app_pid > 0 && db_pid > 0);

    int status = 0;
    CHECK(manager.stop("app.service", err) == 0);
    CHECK(waitpid(app_pid, &status, 0) == app_pid);
    manager.handle_child(app_pid, status);
    CHECK(waitpid(db_pid, &status, 0) == db_pid);
    manager.handle_child(db_pid, status);
    return 0;
}

int test_unpin_releases_non_explicit_started_unit()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("worker.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("worker.service", err, false) == 0);
    manager.advance();
    int worker = manager.index_of("worker.service");
    CHECK(worker >= 0);
    CHECK(manager.units()[static_cast<size_t>(worker)].auto_pulled);
    pid_t pid = manager.units()[static_cast<size_t>(worker)].main_pid;
    CHECK(pid > 0);

    manager.set_pinned(worker, true);
    CHECK(manager.units()[static_cast<size_t>(worker)].svc.state == FARO_STARTED);
    manager.set_pinned(worker, false);
    CHECK(manager.units()[static_cast<size_t>(worker)].svc.state == FARO_STOPPING);

    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    manager.handle_child(pid, status);
    CHECK(manager.units()[static_cast<size_t>(worker)].svc.state == FARO_STOPPED);
    return 0;
}

int test_stop_waits_for_hard_dependent_exit()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("app.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = db.service\n"));
    CHECK(tree.write_unit("db.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("app.service", err) == 0);
    manager.advance();
    int app = manager.index_of("app.service");
    int db = manager.index_of("db.service");
    CHECK(app >= 0 && db >= 0);
    pid_t app_pid = manager.units()[static_cast<size_t>(app)].main_pid;
    pid_t db_pid = manager.units()[static_cast<size_t>(db)].main_pid;
    CHECK(app_pid > 0 && db_pid > 0);

    /* dinit refuses to stop a dependency while a hard dependent is active;
     * --force is required to cascade the stop. */
    CHECK(manager.stop("db.service", err) != 0);
    CHECK(err.find("--force") != std::string::npos);
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STARTED);

    /* Stopping the dependency asks the dependent to stop first, but must
     * leave the dependency running until that dependent has really exited. */
    CHECK(manager.stop("db.service", err, true) == 0);
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STARTED);
    CHECK(manager.units()[static_cast<size_t>(db)].stop_deferred);
    CHECK(manager.units()[static_cast<size_t>(app)].svc.state == FARO_STOPPING);

    int status = 0;
    CHECK(waitpid(app_pid, &status, 0) == app_pid);
    manager.handle_child(app_pid, status);
    CHECK(manager.units()[static_cast<size_t>(app)].svc.state == FARO_STOPPED);
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STOPPING);

    CHECK(waitpid(db_pid, &status, 0) == db_pid);
    manager.handle_child(db_pid, status);
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STOPPED);
    return 0;
}

int test_start_cancels_deferred_restart_intent()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("app.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = db.service\n"));
    CHECK(tree.write_unit("db.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("app.service", err) == 0);
    manager.advance();
    int app = manager.index_of("app.service");
    int db = manager.index_of("db.service");
    CHECK(app >= 0 && db >= 0);
    pid_t app_pid = manager.units()[static_cast<size_t>(app)].main_pid;
    pid_t db_pid = manager.units()[static_cast<size_t>(db)].main_pid;
    CHECK(app_pid > 0 && db_pid > 0);

    /* The restart is held until app actually exits. */
    CHECK(manager.restart_service("db.service", err, true) == 0);
    CHECK(manager.units()[static_cast<size_t>(db)].stop_deferred);
    CHECK(manager.units()[static_cast<size_t>(db)].restart_after_stop);

    /* An explicit start cancels the pending stop and the restart it was
     * deferred for. */
    CHECK(manager.start("db.service", err) == 0);
    CHECK(!manager.units()[static_cast<size_t>(db)].restart_after_stop);
    CHECK(!manager.units()[static_cast<size_t>(db)].stop_deferred);
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STARTED);
    CHECK(manager.units()[static_cast<size_t>(db)].main_pid == db_pid);

    CHECK(manager.stop("app.service", err) == 0);
    int status = 0;
    CHECK(waitpid(app_pid, &status, 0) == app_pid);
    manager.handle_child(app_pid, status);
    CHECK(manager.units()[static_cast<size_t>(db)].main_pid == db_pid);
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STARTED);

    /* A later ordinary stop must not resurrect a cancelled restart intent. */
    CHECK(manager.stop("db.service", err) == 0);
    CHECK(waitpid(db_pid, &status, 0) == db_pid);
    manager.handle_child(db_pid, status);
    manager.advance();
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STOPPED);
    CHECK(manager.units()[static_cast<size_t>(db)].svc.target == FARO_STOPPED);
    CHECK(manager.units()[static_cast<size_t>(db)].svc.pid == 0);
    return 0;
}

int test_prepared_by_waits_for_target_and_hard_dependents()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("prep.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));
    CHECK(tree.write_unit("db.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "prepared-by = prep.service\n"));
    CHECK(tree.write_unit("app.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = db.service\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("app.service", err) == 0);
    manager.advance();
    int app = manager.index_of("app.service");
    int db = manager.index_of("db.service");
    int prep = manager.index_of("prep.service");
    CHECK(app >= 0 && db >= 0 && prep >= 0);
    pid_t app_pid = manager.units()[static_cast<size_t>(app)].main_pid;
    pid_t db_pid = manager.units()[static_cast<size_t>(db)].main_pid;
    pid_t prep_pid = manager.units()[static_cast<size_t>(prep)].main_pid;
    CHECK(app_pid > 0 && db_pid > 0 && prep_pid > 0);

    /* db is held because app has not exited; the preparation unit must stay
     * running while db itself is still alive. */
    CHECK(manager.restart_service("db.service", err, true) == 0);
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STARTED);
    CHECK(manager.units()[static_cast<size_t>(db)].stop_deferred);
    CHECK(manager.units()[static_cast<size_t>(prep)].svc.state == FARO_STARTED);
    CHECK(manager.units()[static_cast<size_t>(prep)].main_pid == prep_pid);

    int status = 0;
    CHECK(waitpid(app_pid, &status, 0) == app_pid);
    manager.handle_child(app_pid, status);
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STOPPING);
    CHECK(manager.units()[static_cast<size_t>(prep)].svc.state == FARO_STARTED);

    CHECK(waitpid(db_pid, &status, 0) == db_pid);
    manager.handle_child(db_pid, status);
    /* db exits first; only then is prep stopped, and db waits for it. */
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STOPPED);
    CHECK(manager.units()[static_cast<size_t>(db)].restart_waiting_prepared);
    CHECK(manager.units()[static_cast<size_t>(prep)].svc.state == FARO_STOPPING);

    CHECK(waitpid(prep_pid, &status, 0) == prep_pid);
    manager.handle_child(prep_pid, status);
    manager.advance();
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STARTED);
    CHECK(manager.units()[static_cast<size_t>(prep)].svc.state == FARO_STARTED);
    pid_t new_db_pid = manager.units()[static_cast<size_t>(db)].main_pid;
    pid_t new_prep_pid = manager.units()[static_cast<size_t>(prep)].main_pid;
    CHECK(new_db_pid > 0 && new_db_pid != db_pid);
    CHECK(new_prep_pid > 0 && new_prep_pid != prep_pid);

    CHECK(manager.stop("app.service", err, true) == 0);
    pid_t new_app_pid = manager.units()[static_cast<size_t>(app)].main_pid;
    if (new_app_pid > 0) {
        CHECK(waitpid(new_app_pid, &status, 0) == new_app_pid);
        manager.handle_child(new_app_pid, status);
    }
    CHECK(manager.stop("db.service", err) == 0);
    CHECK(waitpid(new_db_pid, &status, 0) == new_db_pid);
    manager.handle_child(new_db_pid, status);
    manager.advance();
    pid_t remaining_prep = manager.units()[static_cast<size_t>(prep)].main_pid;
    if (remaining_prep > 0) {
        CHECK(waitpid(remaining_prep, &status, 0) == remaining_prep);
        manager.handle_child(remaining_prep, status);
    }
    return 0;
}

int test_dependency_failure_retry_then_exhausts_limit()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("db.service",
                          "type = scripted\n"
                          "command = /bin/false\n"
                          "restart = no\n"));
    CHECK(tree.write_unit("app.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = db.service\n"
                          "restart = always\n"
                          "restart-delay = 0\n"
                          "restart-limit-count = 2\n"
                          "restart-limit-interval = 3600\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    (void)manager.start("app.service", err);
    manager.advance();
    int app = manager.index_of("app.service");
    int db = manager.index_of("db.service");
    CHECK(app >= 0 && db >= 0);

    int status = 0;
    for (int round = 0; round < 100 && manager.units()[static_cast<size_t>(db)].main_pid > 0;
         round++) {
        pid_t pid = manager.units()[static_cast<size_t>(db)].main_pid;
        pid_t reaped = waitpid(pid, &status, WNOHANG);

        if (reaped > 0) {
            manager.handle_child(reaped, status);
        }
        manager.advance();
        usleep(1000);
    }
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STOPPED);
    CHECK(manager.units()[static_cast<size_t>(app)].svc.failed == 1);
    CHECK(manager.units()[static_cast<size_t>(app)].restart_count == 1);
    CHECK(manager.units()[static_cast<size_t>(app)].restart_pending);
    CHECK(manager.units()[static_cast<size_t>(app)].restart_timer >= 0);

    /* The first retry is allowed, but it fails again on the same dead
     * dependency and consumes the second start-limit slot. */
    CHECK(run_loop_for(&loop.loop, 50ull * 1000000ull));
    manager.advance();
    const faro::Unit &u = manager.units()[static_cast<size_t>(app)];
    CHECK(u.svc.state == FARO_STOPPED);
    CHECK(u.svc.target == FARO_STOPPED);
    CHECK(u.svc.failed == 1);
    CHECK(u.restart_count == 1);
    CHECK(!u.restart_pending);
    CHECK(u.restart_timer < 0);
    CHECK(u.main_pid == 0);
    return 0;
}

int test_reload_keeps_prepared_wait_across_index_reorder()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("prep.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));
    CHECK(tree.write_unit("db.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "prepared-by = prep.service\n"));
    CHECK(tree.write_unit("app.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = db.service\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("app.service", err) == 0);
    manager.advance();
    int app = manager.index_of("app.service");
    int db = manager.index_of("db.service");
    int prep = manager.index_of("prep.service");
    CHECK(app >= 0 && db >= 0 && prep >= 0);
    pid_t app_pid = manager.units()[static_cast<size_t>(app)].main_pid;
    pid_t db_pid = manager.units()[static_cast<size_t>(db)].main_pid;
    pid_t prep_pid = manager.units()[static_cast<size_t>(prep)].main_pid;
    CHECK(app_pid > 0 && db_pid > 0 && prep_pid > 0);

    CHECK(manager.restart_service("db.service", err, true) == 0);
    int status = 0;
    CHECK(waitpid(app_pid, &status, 0) == app_pid);
    manager.handle_child(app_pid, status);
    CHECK(waitpid(db_pid, &status, 0) == db_pid);
    manager.handle_child(db_pid, status);
    CHECK(manager.units()[static_cast<size_t>(db)].restart_waiting_prepared);
    CHECK(manager.units()[static_cast<size_t>(prep)].svc.state == FARO_STOPPING);

    /* Reload while prep is still stopping.  The unit table is rebuilt, so a
     * waiter that stored an index would now point at the wrong unit. */
    CHECK(tree.write_unit("aaa.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));
    CHECK(manager.reload(err));
    db = manager.index_of("db.service");
    prep = manager.index_of("prep.service");
    app = manager.index_of("app.service");
    CHECK(db >= 0 && prep >= 0 && app >= 0);
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STOPPED);
    CHECK(manager.units()[static_cast<size_t>(db)].restart_waiting_prepared);

    CHECK(waitpid(prep_pid, &status, 0) == prep_pid);
    manager.handle_child(prep_pid, status);
    manager.advance();
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STARTED);
    CHECK(manager.units()[static_cast<size_t>(prep)].svc.state == FARO_STARTED);
    pid_t new_db_pid = manager.units()[static_cast<size_t>(db)].main_pid;
    pid_t new_prep_pid = manager.units()[static_cast<size_t>(prep)].main_pid;
    CHECK(new_db_pid > 0 && new_db_pid != db_pid);
    CHECK(new_prep_pid > 0 && new_prep_pid != prep_pid);

    CHECK(manager.stop("app.service", err, true) == 0);
    pid_t new_app_pid = manager.units()[static_cast<size_t>(app)].main_pid;
    if (new_app_pid > 0) {
        CHECK(waitpid(new_app_pid, &status, 0) == new_app_pid);
        manager.handle_child(new_app_pid, status);
    }
    CHECK(manager.stop("db.service", err) == 0);
    CHECK(waitpid(new_db_pid, &status, 0) == new_db_pid);
    manager.handle_child(new_db_pid, status);
    manager.advance();
    pid_t remaining_prep = manager.units()[static_cast<size_t>(prep)].main_pid;
    if (remaining_prep > 0) {
        CHECK(waitpid(remaining_prep, &status, 0) == remaining_prep);
        manager.handle_child(remaining_prep, status);
    }
    return 0;
}

int test_shared_dependency_keeps_running_when_one_edge_is_removed()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("db.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));
    CHECK(tree.write_unit("app1.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = db.service\n"));
    CHECK(tree.write_unit("app2.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = db.service\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("app1.service", err) == 0);
    CHECK(manager.start("app2.service", err) == 0);
    manager.advance();
    int app1 = manager.index_of("app1.service");
    int app2 = manager.index_of("app2.service");
    int db = manager.index_of("db.service");
    CHECK(app1 >= 0 && app2 >= 0 && db >= 0);
    pid_t app1_pid = manager.units()[static_cast<size_t>(app1)].main_pid;
    pid_t app2_pid = manager.units()[static_cast<size_t>(app2)].main_pid;
    pid_t db_pid = manager.units()[static_cast<size_t>(db)].main_pid;
    CHECK(app1_pid > 0 && app2_pid > 0 && db_pid > 0);

    /* app1 goes away, but app2 still consumes db.  Removing app1's edge must
     * not release the shared dependency. */
    CHECK(manager.stop("app1.service", err) == 0);
    int status = 0;
    CHECK(waitpid(app1_pid, &status, 0) == app1_pid);
    manager.handle_child(app1_pid, status);
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STARTED);
    CHECK(manager.units()[static_cast<size_t>(db)].main_pid == db_pid);

    CHECK(manager.rm_dep(app1, "requires", "db.service", err) == 0);
    manager.advance();
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STARTED);
    CHECK(manager.units()[static_cast<size_t>(db)].main_pid == db_pid);

    /* The last consumer stopping releases db through the normal path. */
    CHECK(manager.stop("app2.service", err) == 0);
    CHECK(waitpid(app2_pid, &status, 0) == app2_pid);
    manager.handle_child(app2_pid, status);
    CHECK(waitpid(db_pid, &status, 0) == db_pid);
    manager.handle_child(db_pid, status);
    CHECK(manager.units()[static_cast<size_t>(db)].svc.state == FARO_STOPPED);
    return 0;
}

int test_permanent_dependency_failure_stops_all_dependents_without_retries()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("db.service",
                          "type = scripted\n"
                          "command = /bin/false\n"
                          "restart = always\n"
                          "restart-limit-count = 1\n"
                          "restart-limit-interval = 3600\n"));
    CHECK(tree.write_unit("app1.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = db.service\n"
                          "restart = always\n"
                          "restart-limit-count = 1\n"
                          "restart-limit-interval = 3600\n"));
    CHECK(tree.write_unit("app2.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = db.service\n"
                          "restart = always\n"
                          "restart-limit-count = 1\n"
                          "restart-limit-interval = 3600\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    (void)manager.start("app1.service", err);
    (void)manager.start("app2.service", err);
    manager.advance();
    int app1 = manager.index_of("app1.service");
    int app2 = manager.index_of("app2.service");
    int db = manager.index_of("db.service");
    CHECK(app1 >= 0 && app2 >= 0 && db >= 0);

    int status = 0;
    for (int round = 0; round < 200; round++) {
        bool any_child = false;

        for (const auto &unit : manager.units()) {
            if (unit.main_pid <= 0) {
                continue;
            }
            pid_t reaped = waitpid(unit.main_pid, &status, WNOHANG);
            if (reaped > 0) {
                manager.handle_child(reaped, status);
                any_child = true;
            }
        }
        manager.advance();
        bool settled = true;
        for (int i : {app1, app2, db}) {
            if (manager.units()[static_cast<size_t>(i)].svc.state != FARO_STOPPED ||
                manager.units()[static_cast<size_t>(i)].restart_pending ||
                manager.units()[static_cast<size_t>(i)].restart_timer >= 0) {
                settled = false;
            }
        }
        if (settled) {
            break;
        }
        usleep(1000 * static_cast<useconds_t>(any_child ? 1 : 2));
    }

    for (int i : {app1, app2, db}) {
        const faro::Unit &u = manager.units()[static_cast<size_t>(i)];
        CHECK(u.svc.state == FARO_STOPPED);
        CHECK(u.svc.target == FARO_STOPPED);
        CHECK(u.svc.failed == 1);
        CHECK(u.restart_count == 0);
        CHECK(!u.restart_pending);
        CHECK(u.restart_timer < 0);
        CHECK(u.main_pid == 0);
    }
    return 0;
}

int test_persistent_timer_consumes_missed_event_when_target_active()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(std::filesystem::create_directories(tree.state() + "/timers"));
    const time_t now = time(nullptr);
    const time_t last = now - 2 * 86400;
    {
        std::ofstream state(tree.state() + "/timers/tick.timer");
        state << static_cast<long long>(last) << "\n";
        CHECK(state.good());
    }
    CHECK(tree.write_unit("tick.timer",
                          "type = timer\n"
                          "faro-on-calendar = daily\n"
                          "faro-persistent = yes\n"
                          "faro-unit = worker.service\n"));
    CHECK(tree.write_unit("worker.service",
                          "type = scripted\n"
                          "command = /bin/true\n"
                          "faro-remain-after-exit = yes\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("worker.service", err) == 0);
    int index = manager.index_of("worker.service");
    CHECK(index >= 0);
    CHECK(manager.units()[static_cast<size_t>(index)].svc.state != FARO_STOPPED);
    CHECK(manager.start("tick.timer", err) == 0);

    std::ifstream state(tree.state() + "/timers/tick.timer");
    long long stored = 0;
    CHECK(static_cast<bool>(state >> stored));
    CHECK(stored >= static_cast<long long>(now - 2));
    CHECK(!std::filesystem::exists(tree.state() + "/timers/tick.timer.tmp." +
                                   std::to_string(static_cast<long long>(getpid()))));

    CHECK(manager.stop("tick.timer", err) == 0);
    pid_t worker_pid = manager.units()[static_cast<size_t>(index)].main_pid;
    CHECK(worker_pid > 0);
    CHECK(manager.stop("worker.service", err) == 0);
    int status = 0;
    CHECK(waitpid(worker_pid, &status, 0) == worker_pid);
    manager.handle_child(worker_pid, status);
    return 0;
}

int test_persistent_timer_write_failure_keeps_old_state()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(std::filesystem::create_directories(tree.state() + "/timers"));
    const time_t last = time(nullptr) - 2 * 86400;
    {
        std::ofstream state(tree.state() + "/timers/tick.timer");
        state << static_cast<long long>(last) << "\n";
        CHECK(state.good());
    }
    /* Occupy the temporary path with a directory so the durable write fails
     * before rename.  The old state must survive and the timer must still
     * start with a warning, not abort the manager. */
    const std::string blocked =
        tree.state() + "/timers/tick.timer.tmp." +
        std::to_string(static_cast<long long>(getpid()));
    CHECK(std::filesystem::create_directories(blocked));
    CHECK(tree.write_unit("tick.timer",
                          "type = timer\n"
                          "faro-on-calendar = daily\n"
                          "faro-persistent = yes\n"
                          "faro-unit = worker.service\n"));
    CHECK(tree.write_unit("worker.service",
                          "type = scripted\n"
                          "command = /bin/true\n"
                          "faro-remain-after-exit = yes\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("worker.service", err) == 0);
    CHECK(manager.start("tick.timer", err) == 0);
    std::ifstream state(tree.state() + "/timers/tick.timer");
    long long stored = 0;
    CHECK(static_cast<bool>(state >> stored));
    CHECK(stored == static_cast<long long>(last));
    CHECK(manager.stop("tick.timer", err) == 0);
    int worker = manager.index_of("worker.service");
    CHECK(worker >= 0);
    pid_t worker_pid = manager.units()[static_cast<size_t>(worker)].main_pid;
    CHECK(manager.stop("worker.service", err) == 0);
    if (worker_pid > 0) {
        int status = 0;
        CHECK(waitpid(worker_pid, &status, 0) == worker_pid);
        manager.handle_child(worker_pid, status);
    }
    return 0;
}

int test_template_dynamic_dependencies_and_validation()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    const std::string mount_point = tree.path + "/mountpoint";
    CHECK(tree.write_unit("data.mount",
                          "type = mount\n"
                          "what = none\n"
                          "where = " + mount_point + "\n"
                          "fstype = tmpfs\n"));
    CHECK(tree.write_unit("sink.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));
    CHECK(tree.write_unit("waiter.service",
                          "type = internal\n"));
    CHECK(tree.write_unit("app.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "before = waiter\n"
                          "faro-requires-mounts-for = " + mount_point + "\n"
                          "faro-log-to = sink.service\n"));
    CHECK(tree.write_unit("good.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "before = waiter\n"));
    CHECK(tree.write_unit("bad.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = good@$1.service\n"
                          "depends-on = ghost@$1.service\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.ensure_instance("app@one", err) == 0);
    int app = manager.index_of("app@one.service");
    int waiter = manager.index_of("waiter");
    int mount = manager.index_of("data.mount");
    int sink = manager.index_of("sink.service");
    CHECK(app >= 0 && waiter >= 0 && mount >= 0 && sink >= 0);

    const faro::Unit &app_unit = manager.units()[static_cast<size_t>(app)];
    CHECK(std::find(app_unit.reqs.begin(), app_unit.reqs.end(), mount) !=
          app_unit.reqs.end());
    CHECK(std::find(manager.units()[static_cast<size_t>(waiter)].after.begin(),
                    manager.units()[static_cast<size_t>(waiter)].after.end(),
                    app) != manager.units()[static_cast<size_t>(waiter)].after.end());
    CHECK(app_unit.log_path ==
          manager.units()[static_cast<size_t>(sink)].log_path);

    /* Invalid template names never reach a path join. */
    CHECK(manager.ensure_instance("../outside@x", err) != 0);
    CHECK(err.find("invalid template instance name") != std::string::npos);
    CHECK(manager.ensure_instance("app@one/extra", err) != 0);
    CHECK(err.find("invalid template instance name") != std::string::npos);
    CHECK(manager.ensure_instance("app@bad;value", err) != 0);
    CHECK(err.find("invalid template instance argument") != std::string::npos);
    CHECK(manager.ensure_instance("app@$1", err) != 0);
    CHECK(err.find("invalid template instance argument") != std::string::npos);
    CHECK(manager.ensure_instance("app@ok-name_1.2", err) == 0);

    /* A failed recursive instantiation rolls back every unit it created. */
    size_t before = manager.units().size();
    CHECK(manager.ensure_instance("bad@one", err) != 0);
    CHECK(manager.units().size() == before);
    /* The successful intermediate dependency must not leave a Before= edge
     * pointing at a rolled-back index. */
    waiter = manager.index_of("waiter");
    CHECK(waiter >= 0);
    for (int dep : manager.units()[static_cast<size_t>(waiter)].after) {
        CHECK(dep >= 0 && dep < static_cast<int>(manager.units().size()));
    }
    return 0;
}

int test_reload_recreates_stopped_instance_ordering_deps()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("order.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));
    CHECK(tree.write_unit("later.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));
    CHECK(tree.write_unit("prep.service",
                          "type = scripted\n"
                          "command = /bin/true\n"));
    CHECK(tree.write_unit("app.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("app@one", err) == 0);
    manager.advance();
    int app = manager.index_of("app@one.service");
    CHECK(app >= 0);
    CHECK(manager.units()[static_cast<size_t>(app)].svc.state == FARO_STARTED);
    pid_t pid = manager.units()[static_cast<size_t>(app)].main_pid;
    CHECK(pid > 0);

    /* Create stopped ordering instances, then change the template so the
     * running instance references them through After=/Before=/prepared-by. */
    CHECK(manager.ensure_instance("order@one", err) == 0);
    CHECK(manager.ensure_instance("later@one", err) == 0);
    CHECK(manager.ensure_instance("prep@one", err) == 0);
    CHECK(tree.write_unit("app.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "after = order@$1.service\n"
                          "before = later@$1.service\n"
                          "prepared-by = prep@$1.service\n"));

    CHECK(manager.reload(err));
    app = manager.index_of("app@one.service");
    int order = manager.index_of("order@one.service");
    int later = manager.index_of("later@one.service");
    int prep = manager.index_of("prep@one.service");
    CHECK(app >= 0 && order >= 0 && later >= 0 && prep >= 0);
    CHECK(manager.units()[static_cast<size_t>(app)].svc.state == FARO_STARTED);
    CHECK(manager.units()[static_cast<size_t>(app)].main_pid == pid);
    CHECK(std::find(manager.units()[static_cast<size_t>(app)].after.begin(),
                    manager.units()[static_cast<size_t>(app)].after.end(),
                    order) != manager.units()[static_cast<size_t>(app)].after.end());
    CHECK(std::find(manager.units()[static_cast<size_t>(later)].after.begin(),
                    manager.units()[static_cast<size_t>(later)].after.end(),
                    app) != manager.units()[static_cast<size_t>(later)].after.end());

    CHECK(manager.stop("app@one.service", err) == 0);
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    manager.handle_child(pid, status);
    return 0;
}

int test_status_pin_direction_and_environment()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("app.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));
    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;

    CHECK(manager.load(err));
    int idx = manager.index_of("app");
    CHECK(idx >= 0);
    CHECK(manager.pin_unit(idx, FARO_PIN_STOPPED, err) == 0);
    std::string status = manager.status_json(idx);
    CHECK(status.find("\"pin\":\"stopped\"") != std::string::npos);
    CHECK(status.find("\"pinned\":true") != std::string::npos);
    manager.set_env("FARO_TEST_ENV", "value-1");
    manager.set_env("FARO_EMPTY_ENV", "");
    std::string env = manager.environment_json();
    CHECK(env.find("\"FARO_TEST_ENV=value-1\"") != std::string::npos);
    CHECK(env.find("\"FARO_EMPTY_ENV=\"") != std::string::npos);
    manager.unset_env("FARO_TEST_ENV");
    CHECK(manager.environment_json().find("FARO_TEST_ENV") == std::string::npos);
    return 0;
}

int test_mask_template_instance_without_loading()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("app.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "faro-description = instance-$1\n"));
    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;

    CHECK(manager.load(err));
    CHECK(manager.mask_unit("app@one", err) == 0);
    std::filesystem::path mask = std::filesystem::path(tree.units()) /
                                 "mask.d" / "app@one.service";
    CHECK(std::filesystem::is_symlink(mask));
    CHECK(std::filesystem::read_symlink(mask) == "/dev/null");
    CHECK(manager.start("app@one", err) != 0);
    CHECK(err.find("masked") != std::string::npos);
    CHECK(manager.unmask_unit("app@one", err) == 0);
    CHECK(!std::filesystem::exists(mask));
    CHECK(manager.start("app@one", err) == 0);
    manager.advance();
    int idx = manager.index_of("app@one");
    CHECK(idx >= 0);
    CHECK(manager.units()[static_cast<size_t>(idx)].svc.state == FARO_STARTED);
    pid_t pid = manager.units()[static_cast<size_t>(idx)].main_pid;
    CHECK(pid > 0);
    CHECK(manager.stop("app@one", err) == 0);
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    manager.handle_child(pid, status);

    /* A loaded but stopped instance is unloaded when masked, so it cannot be
     * started again until it is unmasked. */
    CHECK(manager.mask_unit("app@one", err) == 0);
    CHECK(manager.index_of("app@one") < 0);
    CHECK(manager.start("app@one", err) != 0);
    CHECK(manager.unmask_unit("app@one", err) == 0);
    CHECK(manager.start("app@one", err) == 0);
    manager.advance();
    idx = manager.index_of("app@one");
    CHECK(idx >= 0);
    pid = manager.units()[static_cast<size_t>(idx)].main_pid;
    CHECK(pid > 0);
    CHECK(manager.stop("app@one", err) == 0);
    CHECK(waitpid(pid, &status, 0) == pid);
    manager.handle_child(pid, status);
    return 0;
}

int test_list_reports_template_bases()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("app.service",
                          "type = process\n"
                          "command = /bin/sleep $1\n"));
    CHECK(tree.write_unit("plain.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));
    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;

    CHECK(manager.load(err));
    CHECK(manager.list_json().find("templates") == std::string::npos);
    std::string list = manager.list_json(true);
    CHECK(list.find("\"app@\"") != std::string::npos);
    CHECK(list.find("\"plain@\"") == std::string::npos);
    CHECK(list.find("\"templates\"") != std::string::npos);
    return 0;
}

int test_reload_refuses_hard_cycle_atomically()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("a.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));
    CHECK(tree.write_unit("b.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"));
    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;

    CHECK(manager.load(err));
    CHECK(manager.start("a", err) == 0);
    manager.advance();
    int a = manager.index_of("a");
    CHECK(a >= 0);
    CHECK(manager.units()[static_cast<size_t>(a)].svc.state == FARO_STARTED);
    pid_t pid = manager.units()[static_cast<size_t>(a)].main_pid;
    CHECK(pid > 0);
    CHECK(tree.write_unit("a.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = b.service\n"));
    CHECK(tree.write_unit("b.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "depends-on = a.service\n"));
    CHECK(!manager.reload(err));
    CHECK(err.find("hard dependency cycle") != std::string::npos);
    a = manager.index_of("a");
    CHECK(a >= 0);
    CHECK(manager.units()[static_cast<size_t>(a)].svc.state == FARO_STARTED);
    CHECK(manager.units()[static_cast<size_t>(a)].main_pid == pid);
    CHECK(manager.units()[static_cast<size_t>(a)].file.spec.requires_names.empty());
    CHECK(manager.stop("a", err) == 0);
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    manager.handle_child(pid, status);
    return 0;
}

int test_template_instance_enable_and_boot()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("app.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "faro-environment = TAG=$1\n"));
    {
        faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
        std::string err;
        CHECK(manager.load(err));
        CHECK(manager.enable_unit("app@one", err) == 0);
        manager.advance();
        int app = manager.index_of("app@one.service");
        CHECK(app >= 0);
        CHECK(manager.units()[static_cast<size_t>(app)].svc.state == FARO_STARTED);
        CHECK(manager.units()[static_cast<size_t>(app)].file.name == "app@one");
        pid_t pid = manager.units()[static_cast<size_t>(app)].main_pid;
        CHECK(pid > 0);

        std::error_code ec;
        std::string link = tree.units() + "/boot.d/app@one.service";
        CHECK(std::filesystem::is_symlink(link, ec));
        CHECK(std::filesystem::read_symlink(link, ec).string() == "../app.service");
        CHECK(manager.enabled_state("app@one.service") == 1);

        CHECK(manager.stop("app@one.service", err) == 0);
        int status = 0;
        CHECK(waitpid(pid, &status, 0) == pid);
        manager.handle_child(pid, status);
    }

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start_boot(err));
    manager.advance();
    int app = manager.index_of("app@one.service");
    CHECK(app >= 0);
    CHECK(manager.units()[static_cast<size_t>(app)].svc.state == FARO_STARTED);
    pid_t pid = manager.units()[static_cast<size_t>(app)].main_pid;
    CHECK(pid > 0);
    CHECK(manager.disable_unit("app@one.service", err) == 0);
    CHECK(manager.enabled_state("app@one.service") == 0);
    CHECK(manager.stop("app@one.service", err) == 0);
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    manager.handle_child(pid, status);
    return 0;
}

int test_reload_rebuilds_active_template_instance()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("app.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "faro-description = $1-first\n"
                          "faro-environment = TAG=$1\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    CHECK(manager.start("app@one", err) == 0);
    manager.advance();
    int app = manager.index_of("app@one.service");
    CHECK(app >= 0);
    CHECK(manager.units()[static_cast<size_t>(app)].svc.state == FARO_STARTED);
    CHECK(manager.units()[static_cast<size_t>(app)].file.spec.description ==
          "one-first");
    pid_t pid = manager.units()[static_cast<size_t>(app)].main_pid;
    CHECK(pid > 0);

    /* Identity-bearing settings still cannot change under a running instance. */
    CHECK(tree.write_unit("app.service",
                          "type = scripted\n"
                          "command = /bin/true\n"
                          "faro-description = $1-second\n"));
    CHECK(!manager.reload(err));
    CHECK(err.find("cannot change Type") != std::string::npos);
    app = manager.index_of("app@one.service");
    CHECK(app >= 0);
    CHECK(manager.units()[static_cast<size_t>(app)].svc.state == FARO_STARTED);
    CHECK(manager.units()[static_cast<size_t>(app)].main_pid == pid);
    CHECK(manager.units()[static_cast<size_t>(app)].file.spec.description ==
          "one-first");

    CHECK(tree.write_unit("app.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "faro-description = $1-second\n"
                          "faro-environment = TAG=$1\n"));
    CHECK(manager.reload(err));
    app = manager.index_of("app@one.service");
    CHECK(app >= 0);
    CHECK(manager.units()[static_cast<size_t>(app)].svc.state == FARO_STARTED);
    CHECK(manager.units()[static_cast<size_t>(app)].main_pid == pid);
    CHECK(manager.units()[static_cast<size_t>(app)].file.spec.description ==
          "one-second");

    CHECK(manager.stop("app@one.service", err) == 0);
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    manager.handle_child(pid, status);
    return 0;
}


int test_dinit_binary_control_protocol()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    CHECK(tree.write_unit("sleeper.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "restart = no\n"));
    CHECK(tree.write_unit("top.service",
                          "type = process\n"
                          "command = /bin/sleep 30\n"
                          "restart = no\n"));

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));
    const std::string path = tree.path + "/control.sock";
    faro::Control control(&loop.loop, manager, path);
    CHECK(control.listen(err));
    manager.set_event_sink([&control](const std::string &line) { control.publish(line); });

    int client = control_connect(path);
    CHECK(client >= 0);

    /* QUERYVERSION: reply 58, min version 1, server version 6. */
    CHECK(control_write_bytes(client, std::string(1, static_cast<char>(0))));
    CHECK(run_loop_for(&loop.loop, 200ull * 1000000ull));
    std::string reply = control_read_exact(client, 5);
    CHECK(reply.size() == 5);
    CHECK(static_cast<unsigned char>(reply[0]) == 58);
    CHECK(static_cast<unsigned char>(reply[3]) == 6);

    /* LOADSERVICE: 59, state, handle, target. */
    CHECK(control_write_bytes(client, dinit_name_packet(2, "sleeper.service")));
    CHECK(run_loop_for(&loop.loop, 200ull * 1000000ull));
    reply = control_read_exact(client, 7);
    CHECK(reply.size() == 7);
    CHECK(static_cast<unsigned char>(reply[0]) == 59);
    CHECK(static_cast<unsigned char>(reply[1]) == FARO_STOPPED);
    uint32_t handle = 0;
    std::memcpy(&handle, reply.data() + 2, sizeof(handle));
    CHECK(handle == 0);

    /* SERVICESTATUS6: 70, reserved byte, status buffer (30 bytes). */
    std::string status = std::string(1, static_cast<char>(28));
    status.append(reinterpret_cast<const char *>(&handle), sizeof(handle));
    CHECK(control_write_bytes(client, status));
    CHECK(run_loop_for(&loop.loop, 200ull * 1000000ull));
    reply = control_read_exact(client, 32);
    CHECK(reply.size() == 32);
    CHECK(static_cast<unsigned char>(reply[0]) == 70);
    CHECK(reply[1] == '\0');
    CHECK(static_cast<unsigned char>(reply[2]) == FARO_STOPPED);

    /* STARTSERVICE: PREACK not requested.  A STARTED event may arrive before
     * the ACK; the reply reader skips events the same way dinitctl does. */
    size_t events = 0;
    CHECK(control_write_bytes(client, dinit_handle_packet(3, 0, handle)));
    CHECK(run_loop_for(&loop.loop, 300ull * 1000000ull));
    int type = control_read_reply(client, events);
    CHECK(type == 50 || type == 61);
    CHECK(events >= 1);
    int idx = manager.index_of("sleeper.service");
    CHECK(idx >= 0);
    CHECK(manager.units()[static_cast<size_t>(idx)].svc.state == FARO_STARTED);

    /* Binary status sees the same live process. */
    CHECK(control_write_bytes(client, status));
    CHECK(run_loop_for(&loop.loop, 200ull * 1000000ull));
    reply = control_read_exact(client, 32);
    CHECK(reply.size() == 32);
    CHECK(static_cast<unsigned char>(reply[0]) == 70);
    CHECK(static_cast<unsigned char>(reply[2]) == FARO_STARTED);

    /* SIGNAL goes through the manager, not a bare kill(2).  SIGCONT is a
     * harmless probe; signal 0 is rejected as a bad signal. */
    std::string sigpacket = std::string(1, static_cast<char>(21));
    int sigcont = SIGCONT;
    sigpacket.append(reinterpret_cast<const char *>(&sigcont), sizeof(sigcont));
    sigpacket.append(reinterpret_cast<const char *>(&handle), sizeof(handle));
    CHECK(control_write_bytes(client, sigpacket));
    CHECK(run_loop_for(&loop.loop, 200ull * 1000000ull));
    do {
        type = control_read_reply(client, events);
    } while (type == 100 || type == 101 || type == 102);
    CHECK(type == 50);

    std::string badsig = std::string(1, static_cast<char>(21));
    int signo_zero = 0;
    badsig.append(reinterpret_cast<const char *>(&signo_zero), sizeof(signo_zero));
    badsig.append(reinterpret_cast<const char *>(&handle), sizeof(handle));
    CHECK(control_write_bytes(client, badsig));
    CHECK(run_loop_for(&loop.loop, 200ull * 1000000ull));
    reply = control_read_exact(client, 1);
    CHECK(reply.size() == 1);
    CHECK(static_cast<unsigned char>(reply[0]) == 75);

    /* No second CLI/back-end: exercise the same dependency packet dinitctl
     * uses.  REGULAR (0) must stay REGULAR on ENABLESERVICE, and the v7 reply
     * reports whether the dependency already existed. */
    CHECK(control_write_bytes(client, dinit_name_packet(2, "top.service")));
    CHECK(run_loop_for(&loop.loop, 200ull * 1000000ull));
    reply = control_read_exact(client, 7);
    CHECK(reply.size() == 7);
    CHECK(static_cast<unsigned char>(reply[0]) == 59);
    uint32_t top_handle = 0;
    std::memcpy(&top_handle, reply.data() + 2, sizeof(top_handle));

    auto dep_packet = [](unsigned char cmd, unsigned char dep_type,
                         uint32_t from, uint32_t to) {
        std::string packet(1, static_cast<char>(cmd));
        packet.push_back(static_cast<char>(dep_type));
        packet.append(reinterpret_cast<const char *>(&from), sizeof(from));
        packet.append(reinterpret_cast<const char *>(&to), sizeof(to));
        return packet;
    };
    CHECK(control_write_bytes(client,
                              dep_packet(14, 0, top_handle, handle)));
    CHECK(run_loop_for(&loop.loop, 200ull * 1000000ull));
    type = control_read_reply(client, events);
    CHECK(type == 50);
    CHECK(manager.index_of("top.service") >= 0 &&
          static_cast<size_t>(manager.index_of("top.service")) < manager.units().size());

    /* ENABLE_SERVICE_V7: 32-byte SERVICESTATUS, flag says the dep already
     * existed (1); the status body describes `sleeper`, still STARTED. */
    CHECK(control_write_bytes(client,
                              dep_packet(29, 0, top_handle, handle)));
    CHECK(run_loop_for(&loop.loop, 200ull * 1000000ull));
    reply = control_read_exact(client, 32);
    CHECK(reply.size() == 32);
    CHECK(static_cast<unsigned char>(reply[0]) == 70);
    CHECK(reply[1] == 1);
    CHECK(static_cast<unsigned char>(reply[2]) == FARO_STARTED);

    /* REM_DEP_V7: flag is did-remove. */
    CHECK(control_write_bytes(client,
                              dep_packet(30, 0, top_handle, handle)));
    CHECK(run_loop_for(&loop.loop, 200ull * 1000000ull));
    reply = control_read_exact(client, 32);
    CHECK(reply.size() == 32);
    CHECK(static_cast<unsigned char>(reply[0]) == 70);
    CHECK(reply[1] == 1);

    /* SETENV must notify binary LISTENENV subscribers with a real environment
     * event, not just mutate the manager's environment table. */
    int listener = control_connect(path);
    CHECK(listener >= 0);
    CHECK(control_write_bytes(listener, std::string(1, static_cast<char>(27))));
    CHECK(run_loop_for(&loop.loop, 200ull * 1000000ull));
    reply = control_read_exact(listener, 1);
    CHECK(reply.size() == 1);
    CHECK(static_cast<unsigned char>(reply[0]) == 50);
    std::string env_packet = std::string(1, static_cast<char>(17));
    uint16_t env_len = 13;
    env_packet.append(reinterpret_cast<const char *>(&env_len), sizeof(env_len));
    env_packet += "FARO_TEST=abc";
    CHECK(control_write_bytes(client, env_packet));
    CHECK(run_loop_for(&loop.loop, 200ull * 1000000ull));
    type = control_read_reply(client, events);
    CHECK(type == 50);
    std::string header = control_read_exact(listener, 5);
    CHECK(header.size() == 5);
    CHECK(static_cast<unsigned char>(header[0]) == 102);
    CHECK(static_cast<unsigned char>(header[1]) == 5);
    uint16_t env_text_len = 0;
    std::memcpy(&env_text_len, header.data() + 3, sizeof(env_text_len));
    std::string env_text = control_read_exact(listener, env_text_len);
    CHECK(env_text.size() == 14 && env_text.back() == '\0');
    CHECK(env_text.compare(0, 13, "FARO_TEST=abc") == 0);
    CHECK(manager.environment_json().find("FARO_TEST") != std::string::npos);
    (void)close(listener);

    /* STOPSERVICE with the gentle flag. */
    CHECK(control_write_bytes(client, dinit_handle_packet(4, 2, handle)));
    CHECK(run_loop_for(&loop.loop, 200ull * 1000000ull));
    type = control_read_reply(client, events);
    CHECK(type == 50 || type == 61 || type == 68);
    pid_t pid = manager.units()[static_cast<size_t>(idx)].main_pid;
    CHECK(pid > 1);
    int wait_status = 0;
    CHECK(waitpid(pid, &wait_status, 0) == pid);
    manager.handle_child(pid, wait_status);
    CHECK(manager.units()[static_cast<size_t>(idx)].svc.state == FARO_STOPPED);

    /* UNLOADSERVICE: 5-byte packet, ACK. */
    std::string unload = std::string(1, static_cast<char>(9));
    unload.append(reinterpret_cast<const char *>(&handle), sizeof(handle));
    CHECK(control_write_bytes(client, unload));
    CHECK(run_loop_for(&loop.loop, 200ull * 1000000ull));
    type = control_read_reply(client, events);
    CHECK(type == 50);
    CHECK(manager.index_of("sleeper.service") < 0);

    (void)close(client);
    return 0;
}
}  // namespace


int test_random_dependency_graph_stays_consistent()
{
    TempTree tree;
    LoopGuard loop;

    CHECK(!tree.path.empty());
    CHECK(loop.initialized);
    constexpr int unit_count = 16;
    std::vector<std::string> names;

    for (int i = 0; i < unit_count; i++) {
        std::string name = "node" + std::to_string(i) + ".service";
        names.push_back(name);
        CHECK(tree.write_unit(name,
                              "type = process\n"
                              "command = /bin/sleep 30\n"
                              "restart = no\n"));
    }

    faro::Manager manager(&loop.loop, tree.units(), tree.logs(), tree.state());
    std::string err;
    CHECK(manager.load(err));

    uint32_t rng = 0x12345678u;
    auto next = [&rng]() {
        rng = rng * 1664525u + 1013904223u;
        return rng;
    };
    auto valid = [&]() -> bool {
        std::vector<int> ids;
        for (const auto &u : manager.units()) {
            ids.push_back(static_cast<int>(u.id));
        }
        std::sort(ids.begin(), ids.end());
        if (std::adjacent_find(ids.begin(), ids.end()) != ids.end()) {
            return false;
        }
        for (size_t i = 0; i < manager.units().size(); i++) {
            const faro::Unit &u = manager.units()[i];
            for (const auto *list : {&u.reqs, &u.wants, &u.milestones, &u.after}) {
                for (int dep : *list) {
                    if (dep < 0 || dep >= static_cast<int>(manager.units().size())) {
                        return false;
                    }
                }
            }
            if (std::find(u.reqs.begin(), u.reqs.end(), static_cast<int>(i)) !=
                    u.reqs.end() ||
                std::find(u.milestones.begin(), u.milestones.end(),
                          static_cast<int>(i)) != u.milestones.end()) {
                return false;
            }
        }
        std::vector<int> state(manager.units().size(), 0);
        auto visit = [&](auto &&self, int v) -> bool {
            if (state[static_cast<size_t>(v)] == 1) {
                return false;
            }
            if (state[static_cast<size_t>(v)] == 2) {
                return true;
            }
            state[static_cast<size_t>(v)] = 1;
            const faro::Unit &u = manager.units()[static_cast<size_t>(v)];
            for (const auto *list : {&u.reqs, &u.milestones}) {
                for (int dep : *list) {
                    if (!self(self, dep)) {
                        return false;
                    }
                }
            }
            state[static_cast<size_t>(v)] = 2;
            return true;
        };
        for (int i = 0; i < static_cast<int>(manager.units().size()); i++) {
            if (!visit(visit, i)) {
                return false;
            }
        }
        return true;
    };

    auto graph_signature = [&]() {
        std::string sig;

        for (const auto &u : manager.units()) {
            sig += u.key + "|r";
            for (int dep : u.reqs) {
                sig += std::to_string(dep) + ",";
            }
            sig += "|w";
            for (int dep : u.wants) {
                sig += std::to_string(dep) + ",";
            }
            sig += "|m";
            for (int dep : u.milestones) {
                sig += std::to_string(dep) + ",";
            }
            sig += "|a";
            for (int dep : u.after) {
                sig += std::to_string(dep) + ",";
            }
            sig += ";";
        }
        return sig;
    };

    CHECK(valid());
    for (int step = 0; step < 600; step++) {
        int from = static_cast<int>(next() % unit_count);
        int to = static_cast<int>(next() % unit_count);
        int op = static_cast<int>(next() % 10);

        if (from != to && op < 6) {
            int rc = manager.add_dep(from, "requires", names[static_cast<size_t>(to)], err);
            CHECK(rc == 0 || err.find("cycle") != std::string::npos);
        } else if (from != to && op >= 6 && op < 9) {
            (void)manager.rm_dep(from, "requires", names[static_cast<size_t>(to)], err);
        } else if (from != to) {
            (void)manager.add_dep(from, "wants", names[static_cast<size_t>(to)], err);
        }
        CHECK(valid());

        if (step % 20 == 19) {
            int which = static_cast<int>(next() % unit_count);
            std::string text =
                "type = process\n"
                "command = /bin/sleep 30\n"
                "restart = no\n";
            int deps = static_cast<int>(next() % 3);
            for (int k = 0; k < deps; k++) {
                int dep = static_cast<int>(next() % unit_count);
                if (dep != which) {
                    text += "depends-on = node" + std::to_string(dep) + ".service\n";
                }
            }
            CHECK(tree.write_unit(names[static_cast<size_t>(which)], text));
            err.clear();
            std::string before = graph_signature();
            int rc = manager.reload_one_unit(names[static_cast<size_t>(which)], err);
            CHECK(rc == 0 || err.find("cycle") != std::string::npos);
            if (rc != 0) {
                /* A rejected reload must leave the live graph untouched. */
                CHECK(graph_signature() == before);
            }
            CHECK(valid());
        }
        manager.advance();
        CHECK(valid());
    }
    CHECK(manager.units().size() == static_cast<size_t>(unit_count));
    return 0;
}

int main()
{
    if (test_live_child_survives_index_reordering() != 0 ||
        test_removed_live_service_is_not_replaced_by_same_name_target() != 0 ||
        test_restart_waits_for_old_child_before_new_instance() != 0 ||
        test_template_instances_expand_arguments() != 0 ||
        test_reload_recreates_stopped_instance_ordering_deps() != 0 ||
        test_mask_template_instance_without_loading() != 0 ||
        test_list_reports_template_bases() != 0 ||
        test_status_pin_direction_and_environment() != 0 ||
        test_reload_refuses_hard_cycle_atomically() != 0 ||
        test_template_dynamic_dependencies_and_validation() != 0 ||
        test_template_instance_enable_and_boot() != 0 ||
        test_reload_rebuilds_active_template_instance() != 0 ||
        test_reload_refuses_identity_change_while_running() != 0 ||
        test_reload_single_unit_is_definition_only() != 0 ||
        test_reload_preserves_stop_timeout_escalation() != 0 ||
        test_reload_preserves_pending_restart() != 0 ||
        test_stop_timeout_survives_timer_exhaustion() != 0 ||
        test_repeated_stop_keeps_remaining_timeout() != 0 ||
        test_start_timeout_survives_timer_exhaustion() != 0 ||
        test_mount_timeout_survives_timer_exhaustion() != 0 ||
        test_mount_result_releases_fd_tag_once() != 0 ||
        test_start_timeout_covers_exec_start_post() != 0 ||
        test_restart_timer_survives_timer_exhaustion() != 0 ||
        test_timer_unit_rearms_after_slot_exhaustion() != 0 ||
        test_reload_rearms_running_timer() != 0 ||
        test_reload_preserves_on_active_baseline() != 0 ||
        test_reload_preserves_on_unit_active_baseline() != 0 ||
        test_reload_preserves_on_unit_inactive_baseline() != 0 ||
        test_explicit_start_promotes_auto_pulled_unit() != 0 ||
        test_stop_waits_for_hard_dependent_exit() != 0 ||
        test_restart_refuses_active_hard_dependent() != 0 ||
        test_pin_started_dependent_blocks_force_restart() != 0 ||
        test_force_restart_restarts_hard_dependents() != 0 ||
        test_force_restart_waits_for_multiple_hard_dependents() != 0 ||
        test_pin_middle_of_diamond_blocks_force_restart() != 0 ||
        test_runtime_add_dep_rejects_cycle() != 0 ||
        test_runtime_dep_edit_aligns_with_dinit_states() != 0 ||
        test_dependency_failure_applies_dependent_restart_policy() != 0 ||
        test_pin_started_failure_removes_pin() != 0 ||
        test_pin_started_takes_effect_while_stopping() != 0 ||
        test_restart_requires_started_state() != 0 ||
        test_start_cancels_deferred_restart_intent() != 0 ||
        test_prepared_by_waits_for_target_and_hard_dependents() != 0 ||
        test_reload_keeps_prepared_wait_across_index_reorder() != 0 ||
        test_dependency_failure_retry_then_exhausts_limit() != 0 ||
        test_shared_dependency_keeps_running_when_one_edge_is_removed() != 0 ||
        test_permanent_dependency_failure_stops_all_dependents_without_retries() != 0 ||
        test_pin_started_keeps_service_running() != 0 ||
        test_start_under_start_pin_starts_service() != 0 ||
        test_start_pin_propagates_through_hard_dependencies() != 0 ||
        test_named_reload_recomputes_pin_propagation() != 0 ||
        test_named_reload_recursive_template_dependencies() != 0 ||
        test_unpin_releases_non_explicit_started_unit() != 0 ||
        test_pinned_stopped_dependency_blocks_dependent_start() != 0 ||
        test_start_cancels_deferred_dependency_stop() != 0 ||
        test_target_stop_resumes_deferred_dependency() != 0 ||
        test_start_during_stopping_replaces_old_instance() != 0 ||
        test_wake_does_not_create_explicit_activation() != 0 ||
        test_load_rejects_hard_dependency_cycle() != 0 ||
        test_persistent_timer_consumes_missed_event_when_target_active() != 0 ||
        test_timer_natural_end_releases_dependencies() != 0 ||
        test_on_unit_active_fires_once_per_activation() != 0 ||
        test_bare_ipv6_listen_is_rejected() != 0 ||
        test_control_named_reload_and_environment_events() != 0 ||
        test_on_unit_inactive_fires_once_per_stop() != 0 ||
        test_control_reply_error_closes_connection() != 0 ||
        test_dinit_binary_control_protocol() != 0 ||
        test_suffixless_timer_lookup_and_enable() != 0 ||
        test_bgprocess_stop_ignores_stale_pid_file() != 0 ||
        test_manual_start_cancels_pending_automatic_restart() != 0 ||
        test_unload_reindexes_live_child() != 0 ||
        test_bgprocess_manual_stop_is_not_a_failure() != 0 ||
        test_notify_bad_line_does_not_drop_readiness() != 0 ||
        test_missing_hard_dependency_fails_start() != 0 ||
        test_self_hard_dependency_is_a_cycle() != 0 ||
        test_scripted_start_exit_runs_stop_hooks() != 0 ||
        test_stop_during_start_pre_skips_exec_stop() != 0 ||
        test_stop_during_start_post_runs_exec_stop() != 0 ||
        test_reload_clears_missing_hard_dependency() != 0 ||
        test_retired_main_does_not_outlive_new_main() != 0 ||
        test_random_dependency_graph_stays_consistent() != 0 ||
        test_persistent_timer_write_failure_keeps_old_state() != 0 ||
        test_sigkill_is_failure() != 0) {
        return 1;
    }
    std::puts("manager child tracking tests: PASS");
    return 0;
}
