# faro

**faro** — 机器的守灯人。一个从零编写的 Linux PID 1 / 服务监督器，使用 C 与 C++，追求小而可预测。

> keeps the light on

faro 不是另一个 systemd。它采用 dinit 的进程与依赖模型、dinit 的扁平 unit 语法，以及少量 systemd 运行时行为中值得借鉴的部分；拒绝我们认为错误的部分：不做沙箱、不做二进制日志、不做 D-Bus、不做 cgroup 资源限额。

[English](README.md) | 简体中文

## 状态

M0 已完整落地，后续功能继续按同一模型扩展：

- 四态服务模型（`STOPPED` / `STARTING` / `STARTED` / `STOPPING`）
- 硬/软依赖（`depends-on`、`waits-for`、`depends-ms`）、显式顺序（`after`、`before`）、激活级联，以及运行时 `add-dep` / `rm-dep`
- `process`、`scripted`、`bgprocess`、`triggered` 服务类型；`faro-exec-start-pre` / `faro-exec-start-post`、`stop-command`、`term-signal`、带次数限制的重启策略
- dinit 风格扁平 unit 文件（`key = value`、`+=`、`#` 注释）；支持无后缀服务文件，`type = internal` 转为 target
- `prepared-by` 预备服务与 `ready-notification = pipefd:N|pipevar:NAME`
- dinit 依赖目录（`waits-for.d`、`depends-on.d`、`depends-ms.d`）
- 纯文本服务日志，支持 `logfile`、`logfile-uid`、`logfile-gid`、`logfile-permissions`；`log-type = none|file`；`faro-log-to` 共享目标日志；`faro-log-max-bytes` / `faro-log-rotate` 在主进程启动时按阈值轮转，`faro-ctl catlog UNIT [LINES]` 输出有界尾部
- 停止生命周期：重复 `stop` 不重置超时、不重复发信号；超时后发最终信号并等待有界回收宽限，`ExecStopPost` 只运行一次且有自己的超时；Hook 启动失败只告警，不会把运行中的服务判为启动失败
- `control-group` 停止等待 cgroup 清空，最终 SIGKILL 使用 `cgroup.kill`；不删除 cgroup 目录
- Linux I/O 优先级：`ioprio = none|idle|best-effort:0..7`
- Unix socket 控制协议（逐行 JSON）与 `faro-ctl`；支持 SIGHUP 或命令触发的在线 `reload`
- 管理器环境文件，支持 `!clear` / `!unset` / `!import`
- `enable`/`disable`（`boot.d` 链接）、`mask`/`unmask`（链接到 `/dev/null`）、`unload`、`is-enabled`
- `failure-conditions=none|process-stops|process-fails`（dinit 语义）
- `type = notify` 就绪通知（`$NOTIFY_SOCKET`、`READY=1`、`STATUS=`、`MAINPID=`）、`faro-notify-access`、`faro-watchdog-sec`，不链接 libsystemd
- `smooth-recovery`、`faro-kill-mode`、`faro-send-sigkill`、`faro-final-kill-signal`、`faro-success-exit-status`、`faro-restart-prevent-exit-status` / `faro-restart-force-exit-status`
- `subscribe`：带快照与单调 `seq` 的逐行 JSON 事件流
- socket unit：`faro-listen-stream` / `faro-listen-datagram` / `faro-listen-fifo`、`faro-accept = yes|no`、fd 3 与 `LISTEN_FDS` / `LISTEN_PID` 传递
- mount unit：`type = mount`，支持 `what` / `where` / `fstype` / `options`；`--fstab` 导入 `/etc/fstab` 并尊重 `noauto`。`UUID=` / `LABEL=` / `PARTUUID=` / `PARTLABEL=` 在挂载时通过 `/dev/disk/by-*` 解析；根入口通过 `MS_REMOUNT` 应用；嵌套挂载获得隐式父依赖；`faro-requires-mounts-for` 对齐 systemd 语义；挂载在带超时的子进程 helper 中执行；本地 fstab 挂载汇总到 `local-fs.target`
- 挂载失败策略：`faro-mount-failure = emergency|continue`；显式值覆盖旧的 `faro-mount-critical`；紧急失败使 `local-fs.target` 与启动事务失败并进入 recovery；非法值一律按 `emergency` 处理（fail closed），不会静默退化为继续启动
- swap unit：`type = swap`，支持 `what` / `options`（`pri`、`discard`）；可从 fstab swap 条目生成，并使用相同的设备标识解析；swap 文件会自动要求其所在挂载先完成；直接调用 `swapon(2)` / `swapoff(2)`，不依赖外部工具
- timer unit：`faro-on-boot`、`faro-on-active`、`faro-on-unit-active`、`faro-on-unit-inactive`，以及支持 minutely/hourly/daily/weekly/monthly/yearly 或 `HH:MM` 的 `faro-on-calendar`
- 作为 PID 1 的早期启动 S0–S8（proc/sys/dev/run，root-ro/fsck-root/root-rw，machine-id，random-seed，hostname），逐阶段 COMPLETE 记录，以及绝不退出的 recovery 模式
- 根 fsck 结果严格处理：仅 0/1 视为成功；2（要求重启）、4（无法修复）、其他非零状态、异常终止和 exec 失败都会让启动阶段失败
- cgroup 放置：加入已存在的 v2 叶子（`run-in-cgroup`、`--cgroup-path`），从不创建或设限
- 进程资源限制：`rlimit-*`（`soft[:hard]`、数字或 `unlimited`），在降权后、exec 前应用
- 主机/容器/cgroup 探测，`faro-ctl environment`
- unit 检查器与稳定诊断码（`faro-check`）
- 自写事件循环：epoll + signalfd + 单调时钟 timer + defer 队列
- 纯文本日志，每个 unit 一个文件
- 关机顺序：先停止依赖方，再卸载；卸载失败时尝试 `MNT_DETACH`，仍失败则保留失败状态并计入未清理 unit；swap 在关机时真实 `swapoff`；PID 1 退出前报告未清理数量

完整行为契约见 [`docs/SPEC.md`](docs/SPEC.md)。文档导航见 [`docs/README.md`](docs/README.md)。

## 构建

```sh
meson setup build
ninja -C build
```

要求：Linux、C18/C++17 工具链（GCC 11+ 或 Clang 18+）、Meson ≥ 1.1、Ninja。无第三方库。glibc 与 musl 均受支持；构建零警告（`-Werror`）。

产物为 `build/faro`、`build/faro-ctl`、`build/faro-check`。

可选的仓库内测试套件（C18 / C++17）：

```sh
meson setup build-tests -Dtests=true
ninja -C build-tests
meson test -C build-tests --print-errorlogs
```

## 快速开始

```sh
mkdir -p /tmp/faro/units /tmp/faro/logs
cp data/examples/*.service /tmp/faro/units/

./build/faro --units /tmp/faro/units --log-dir /tmp/faro/logs \
             --socket /tmp/faro/control.sock &

./build/faro-ctl --socket /tmp/faro/control.sock list
./build/faro-ctl --socket /tmp/faro/control.sock start sleeper
./build/faro-ctl --socket /tmp/faro/control.sock status sleeper
./build/faro-ctl --socket /tmp/faro/control.sock stop sleeper
```

一个 process unit 示例：

```ini
# 示例 sleeper 服务
type = process
command = /usr/bin/sleep 3600
faro-description = 示例 sleeper 服务
depends-on = db.service
after = db.service
restart = on-failure
restart-delay = 2
run-as = nobody
faro-environment = LANG=C
```

## 设计规则

1. **生命周期采用 dinit 模型。** 只有一个状态机，没有 job 对象；取消就是发出相反命令。
2. **语法采用 dinit。** 扁平 `key = value` 文件；原生 dinit 键保留原名，faro 独有功能使用 `faro-*` 键。
3. **一切皆文本。** 日志、IPC 和状态文件都是纯文本。
4. **永不提供沙箱。** 隔离属于容器与虚拟机。faro 只把进程放入已存在的 cgroup。
5. **小文件，无全局变量。** 每个子系统拥有一个目录；manager 是状态的唯一所有者。
6. **绝不对失败撒谎。** 每个启动阶段要么完成，要么进入 recovery；PID 1 不会自行退出。

## 目录

```
include/faro/      C ABI 头文件
src/event/         事件循环、子进程回收
src/core/          服务状态机、spawn
src/unit/          unit 模型与 dinit 扁平语法解析
src/ipc/           JSON 辅助
src/manager/       监督器、控制服务、mount/swap/timer/socket、入口
src/log/           文本日志
src/boot/          早期启动阶段
src/env/           主机/容器/cgroup 探测
cli/faro-ctl/      控制客户端
cli/faro-check/    unit 检查器
data/examples/     示例 unit
tests/             C18 / C++17 测试套件
docs/              规范、架构与兼容性文档
```

## 文档

- [`docs/README.md`](docs/README.md) — 文档索引与维护约定
- [`docs/SPEC.md`](docs/SPEC.md) — 行为契约
- [`docs/ARCH.md`](docs/ARCH.md) — 架构与源码布局
- [`docs/IPC.md`](docs/IPC.md) — 控制协议
- [`docs/COMPAT.md`](docs/COMPAT.md) — 支持/不支持的项目
- [`docs/EARLY-BOOT.md`](docs/EARLY-BOOT.md) — 早期启动阶段
- [`docs/BOOT-LAYERS.md`](docs/BOOT-LAYERS.md) — bootstrap 与 mount manager 的层次边界
- [`docs/DINIT-BOOT-REFERENCE.md`](docs/DINIT-BOOT-REFERENCE.md) — Artix dinit 作为裸机 PID 1 的参考
- [`docs/PROVENANCE.md`](docs/PROVENANCE.md) — 设计来源
- [`docs/STYLE.md`](docs/STYLE.md) — 代码风格与构建规则
- [`tests/README.md`](tests/README.md) — 测试套件结构与覆盖范围

## 许可

MIT。见 [`LICENSE`](LICENSE)。
