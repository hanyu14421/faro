test_service_state = executable(
  'test-service-state',
  ['c/test_service_state.c', '../src/core/service.c'],
  include_directories: include_directories('../include'),
  install: false,
)
test('service-state', test_service_state)

test_unit_parser = executable(
  'test-unit-parser',
  'cpp/test_unit_parser.cpp',
  dependencies: [core_dep],
  install: false,
)
test('unit-parser', test_unit_parser)

test_json = executable(
  'test-json',
  'cpp/test_json.cpp',
  dependencies: [core_dep],
  install: false,
)
test('json', test_json)

test_timer_calendar = executable(
  'test-timer-calendar',
  'cpp/test_timer_calendar.cpp',
  dependencies: [core_dep],
  install: false,
)
test('timer-calendar', test_timer_calendar)

test_event_loop = executable(
  'test-event-loop',
  ['c/test_event_loop.c', '../src/event/loop.c', '../src/event/reap.c'],
  include_directories: include_directories('../include'),
  install: false,
)
test('event-loop', test_event_loop)

test_spawn_lifecycle = executable(
  'test-spawn-lifecycle',
  ['c/test_spawn_lifecycle.c', '../src/core/spawn.c', '../src/core/service.c',
   '../src/event/loop.c', '../src/event/reap.c'],
  include_directories: include_directories('../include'),
  install: false,
)
test('spawn-lifecycle', test_spawn_lifecycle)

test_pidref = executable(
  'test-pidref',
  ['c/test_pidref.c', '../src/core/pidref.c'],
  include_directories: include_directories('../include'),
  install: false,
)
test('pidref', test_pidref)

manager_test_sources = files(
  '../src/manager/manager.cpp',
  '../src/manager/manager_commands.cpp',
  '../src/manager/report.cpp',
  '../src/manager/spawn_host.cpp',
  '../src/manager/spawn_bg.cpp',
  '../src/manager/spawn_start.cpp',
  '../src/manager/spawn_restart.cpp',
  '../src/manager/spawn_stop.cpp',
  '../src/manager/manager_util.cpp',
  '../src/manager/enable.cpp',
  '../src/manager/device.cpp',
  '../src/manager/mount_common.cpp',
  '../src/manager/mount.cpp',
  '../src/manager/mount_fstab.cpp',
  '../src/manager/swap.cpp',
  '../src/env/detect.cpp',
  '../src/manager/control.cpp',
  '../src/manager/control_commands.cpp',
  '../src/manager/control_binary.cpp',
)

test_manager_child_tracking = executable(
  'test-manager-child-tracking',
  ['cpp/test_manager_child_tracking.cpp'] + manager_test_sources,
  dependencies: [core_dep],
  install: false,
)
test('manager-child-tracking', test_manager_child_tracking)
