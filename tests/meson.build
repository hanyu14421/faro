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
