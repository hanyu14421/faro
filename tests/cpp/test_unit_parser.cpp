// Faro test suite — flat unit parser tests.
// SPDX-License-Identifier: MIT
#include "unit/unit.hpp"
#include "unit/unit_internal.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

namespace {

int failures = 0;

#define CHECK(expr) do { \
    if (!(expr)) { \
        std::fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #expr); \
        failures++; \
    } \
} while (0)

class TempDir {
public:
    TempDir()
    {
        char pattern[] = "/tmp/faro-test-XXXXXX";
        char *created = mkdtemp(pattern);
        if (created != nullptr) {
            path_ = created;
        }
    }

    ~TempDir()
    {
        if (!path_.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path_, ec);
        }
    }

    std::string file(const std::string &name, const std::string &contents) const
    {
        std::string path = path_ + "/" + name;
        std::ofstream out(path);
        out << contents;
        out.close();
        return out ? path : std::string();
    }

    bool valid() const { return !path_.empty(); }

private:
    std::string path_;
};

void test_flat_service()
{
    TempDir dir;
    CHECK(dir.valid());
    if (!dir.valid()) {
        return;
    }

    const std::string path = dir.file(
        "worker.service",
        "# flat syntax\n"
        "command = /bin/echo hello\n"
        "command += again\n"
        "depends-on = network.service storage\n"
        "waits-for = logger.service\n"
        "depends-ms = base.target\n"
        "after = alpha.service\n"
        "before = beta.service\n"
        "restart = on-failure\n"
        "restart-delay = 3\n"
        "faro-description = \"worker process\"\n"
        "faro-notify-access = all\n");
    CHECK(!path.empty());

    faro::UnitFile unit = faro::parse_unit_file(path);
    CHECK(unit.ok());
    CHECK(unit.kind == faro::UnitKind::Service);
    CHECK(unit.name == "worker");
    CHECK(unit.spec.exec_start.size() == 3u);
    CHECK(unit.spec.exec_start[0] == "/bin/echo");
    CHECK(unit.spec.exec_start[1] == "hello");
    CHECK(unit.spec.exec_start[2] == "again");
    CHECK(unit.spec.requires_names.size() == 2u);
    CHECK(unit.spec.requires_names[0] == "network");
    CHECK(unit.spec.requires_names[1] == "storage");
    CHECK(unit.spec.wants_names.size() == 1u);
    CHECK(unit.spec.wants_names[0] == "logger");
    CHECK(unit.spec.milestones_names.size() == 1u);
    CHECK(unit.spec.milestones_names[0] == "base");
    CHECK(unit.spec.after_names.size() == 1u);
    CHECK(unit.spec.after_names[0] == "alpha");
    CHECK(unit.spec.before_names.size() == 1u);
    CHECK(unit.spec.before_names[0] == "beta");
    CHECK(unit.spec.restart == faro::RestartPolicy::OnFailure);
    CHECK(unit.spec.restart_sec == 3);
    CHECK(unit.spec.description == "worker process");
    CHECK(unit.spec.notify_access == faro::NotifyAccess::All);
}

void test_mount_policy_precedence()
{
    TempDir dir;
    CHECK(dir.valid());
    if (!dir.valid()) {
        return;
    }

    const std::string path = dir.file(
        "data.mount",
        "what = /dev/test\n"
        "where = /data\n"
        "fstype = ext4\n"
        "faro-mount-critical = yes\n"
        "faro-mount-failure = continue\n");
    faro::UnitFile unit = faro::parse_unit_file(path);

    CHECK(unit.ok());
    CHECK(unit.kind == faro::UnitKind::Mount);
    CHECK(unit.mount.what == "/dev/test");
    CHECK(unit.mount.where == "/data");
    CHECK(unit.mount.fstype == "ext4");
    CHECK(unit.mount.critical);
    CHECK(unit.mount.failure_action == faro::MountFailureAction::Continue);
    CHECK(!faro::mount_is_emergency(unit.mount));
}

void test_invalid_extension_and_syntax()
{
    TempDir dir;
    CHECK(dir.valid());
    if (!dir.valid()) {
        return;
    }

    const std::string path = dir.file(
        "broken.service",
        "command = /bin/true\n"
        "faro-not-a-real-key = yes\n"
        "this line has no equals\n");
    faro::UnitFile unit = faro::parse_unit_file(path);

    CHECK(!unit.ok());
    bool saw_extension_error = false;
    bool saw_syntax_error = false;
    for (const faro::Diag &diag : unit.diags) {
        if (diag.code == "FARO.E.UNIT.EXT") {
            saw_extension_error = true;
        }
        if (diag.code == "FARO.E.UNIT.SYNTAX") {
            saw_syntax_error = true;
        }
    }
    CHECK(saw_extension_error);
    CHECK(saw_syntax_error);
}

void test_signed_limits_and_duration_diagnostics()
{
    TempDir dir;
    CHECK(dir.valid());
    if (!dir.valid()) {
        return;
    }

    const std::string good = dir.file(
        "limits.service",
        "command = /bin/true\n"
        "nice = -5\n"
        "oom-score-adj = -500\n"
        "restart-delay = 5s\n");
    faro::UnitFile unit = faro::parse_unit_file(good);

    CHECK(unit.ok());
    CHECK(unit.spec.nice == -5);
    CHECK(unit.spec.oom_score_adj == -500);

    const std::string bad = dir.file(
        "bad-duration.service",
        "command = /bin/true\n"
        "restart-delay = 5m\n");
    faro::UnitFile broken = faro::parse_unit_file(bad);

    CHECK(!broken.ok());
    bool saw_duration = false;
    for (const faro::Diag &diag : broken.diags) {
        if (diag.code == "FARO.E.UNIT.DURATION") {
            saw_duration = true;
        }
    }
    CHECK(saw_duration);
}

void test_numeric_and_command_validation()
{
    bool ok = true;
    CHECK(faro::unit_detail::parse_duration("nan", -1.0, &ok) < 0.0 && !ok);
    CHECK(faro::unit_detail::parse_duration("inf", -1.0, &ok) < 0.0 && !ok);
    CHECK(faro::unit_detail::parse_duration("1e300", -1.0, &ok) < 0.0 && !ok);
    CHECK(faro::unit_detail::parse_duration("5m", -1.0, &ok) < 0.0 && !ok);
    CHECK(faro::unit_detail::parse_duration("5min", -1.0, &ok) == 300.0 && ok);

    int mode = -1;
    CHECK(faro::unit_detail::parse_octal("022", mode, 0777) && mode == 022);
    CHECK(!faro::unit_detail::parse_octal("", mode, 0777));
    CHECK(!faro::unit_detail::parse_octal("8", mode, 0777));
    CHECK(!faro::unit_detail::parse_octal("1000", mode, 0777));

    std::vector<std::string> args = faro::unit_detail::split_command("echo a\\ b \"c d\"", &ok);
    CHECK(ok);
    CHECK(args.size() == 3u);
    CHECK(args[0] == "echo");
    CHECK(args[1] == "a b");
    CHECK(args[2] == "c d");
    args = faro::unit_detail::split_command("echo \"unterminated", &ok);
    CHECK(!ok && args.empty());
    args = faro::unit_detail::split_command("echo trailing\\", &ok);
    CHECK(!ok && args.empty());
}

void test_missing_file_diagnostic()
{
    faro::UnitFile unit = faro::parse_unit_file("/no/such/faro-test-unit.service");
    CHECK(!unit.ok());
    CHECK(!unit.diags.empty());
    CHECK(unit.diags[0].code == "FARO.E.UNIT.OPEN");
}

}  // namespace

int main()
{
    test_flat_service();
    test_mount_policy_precedence();
    test_invalid_extension_and_syntax();
    test_signed_limits_and_duration_diagnostics();
    test_numeric_and_command_validation();
    test_missing_file_diagnostic();
    if (failures != 0) {
        std::fprintf(stderr, "unit parser tests: %d failure(s)\n", failures);
        return 1;
    }
    std::puts("unit parser tests: PASS");
    return 0;
}
