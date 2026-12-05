project('faro', ['c', 'cpp'],
  version: '0.1.0',
  license: 'MIT',
  meson_version: '>=1.1',
  default_options: [
    'warning_level=3',
    'werror=true',
    'c_std=c18',
    'cpp_std=c++20',
    'b_ndebug=if-release',
  ])

cc = meson.get_compiler('c')
cxx = meson.get_compiler('cpp')

# C23 where the compiler has it (GCC 9+ understands -std=c2x), C18 otherwise.
# Only features GCC 11 already accepts are used (attributes, [[noreturn]]);
# nullptr/constexpr/typeof stay out so musl-gcc builds keep working.
if cc.has_argument('-std=c2x')
  add_project_arguments('-std=c2x', language: 'c')
endif

c_warn_candidates = [
  '-Wshadow', '-Wstrict-prototypes', '-Wmissing-prototypes',
  '-Wold-style-definition', '-Wvla', '-Wformat=2', '-Wundef',
  '-Wpointer-arith', '-Wwrite-strings', '-Wswitch-enum',
  '-Wnull-dereference', '-Wduplicated-cond', '-Wlogical-op',
  '-Wformat-signedness', '-Wcast-qual', '-Wdouble-promotion',
]

cxx_warn_candidates = [
  '-Wnon-virtual-dtor', '-Wold-style-cast', '-Woverloaded-virtual',
  '-Wcast-align', '-Wuseless-cast', '-Wnull-dereference',
  '-Wswitch-enum', '-Wshadow',
]

c_flags = []
foreach flag : c_warn_candidates
  if cc.has_argument(flag)
    c_flags += flag
  endif
endforeach

cxx_flags = []
foreach flag : cxx_warn_candidates
  if cxx.has_argument(flag)
    cxx_flags += flag
  endif
endforeach

add_project_arguments(c_flags, language: 'c')
add_project_arguments(cxx_flags, language: 'cpp')
add_project_arguments('-D_GNU_SOURCE', language: ['c', 'cpp'])

inc = include_directories('include')
inc_src = include_directories('src')

core_sources = files(
  'src/event/loop.c',
  'src/boot/boot.c',
  'src/event/reap.c',
  'src/core/service.c',
  'src/core/spawn.c',
  'src/log/log.c',
)

# C++ side of the core: unit model and parsing, diagnostics, IPC payloads.
cpp_core_sources = files(
  'src/unit/ini.cpp',
  'src/unit/unit.cpp',
  'src/ipc/json.cpp',
  'src/manager/cgroup.cpp',
  'src/manager/timer.cpp',
  'src/manager/socket.cpp',
  'src/manager/events.cpp',
  'src/manager/timer_calendar.cpp',
)

faro_core = static_library('faro_core',
  core_sources + cpp_core_sources,
  include_directories: [inc, inc_src],
  install: false,
)

core_dep = declare_dependency(
  link_with: faro_core,
  include_directories: [inc, inc_src],
)

executable('faro',
  ['src/manager/main.cpp', 'src/manager/manager.cpp', 'src/manager/report.cpp', 'src/manager/spawn_host.cpp',
   'src/manager/manager_util.cpp', 'src/manager/enable.cpp',
   'src/env/detect.cpp',
   'src/manager/control.cpp'],
  dependencies: [core_dep],
  install: false,
)

executable('faro-ctl',
  ['cli/faro-ctl/main.cpp'],
  dependencies: [core_dep],
  install: false,
)

executable('faro-check',
  ['cli/faro-check/main.cpp'],
  dependencies: [core_dep],
  install: false,
)

if get_option('tests')
  subdir('tests')
endif
