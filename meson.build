project('faro', ['c', 'cpp'],
  version: '0.1.0',
  license: 'MIT',
  meson_version: '>=1.1',
  default_options: [
    'warning_level=3',
    'werror=true',
    'c_std=c18',
    'cpp_std=c++17',
    'b_ndebug=if-release',
  ])

fs = import('fs')
cc = meson.get_compiler('c')
cxx = meson.get_compiler('cpp')

# C23 where the compiler names it, c2x where that is the spelling (GCC 11),
# plain C18 otherwise. Only standard attributes are used, never GNU ones.
c_std_flag = ''
if get_option('c23')
  if cc.has_argument('-std=c23')
    c_std_flag = '-std=c23'
  elif cc.has_argument('-std=c2x')
    c_std_flag = '-std=c2x'
  endif
endif
if c_std_flag != ''
  add_project_arguments(c_std_flag, language: 'c')
endif

# Same rule for C++: C++23 where the compiler names it, c++2b where that is
# the spelling (Clang 15), C++17 otherwise.
cpp_std_flag = ''
if get_option('cpp23')
  if cxx.has_argument('-std=c++23')
    cpp_std_flag = '-std=c++23'
  elif cxx.has_argument('-std=c++2b')
    cpp_std_flag = '-std=c++2b'
  endif
endif
if cpp_std_flag != ''
  add_project_arguments(cpp_std_flag, language: 'cpp')
endif

# Feature-test the standard attributes instead of trusting __STDC_VERSION__:
# GCC 11 reports C2x but ignores [[noreturn]]. Compilers without them get the
# empty fallbacks from attrs.h.
have_attrs = false
if c_std_flag != ''
  have_attrs = cc.compiles('''
    [[nodiscard]] int f(void);
    int f(void) { return 1; }
    int main(void) { int x = f(); (void)x; return 0; }
  ''', args: c_std_flag)
endif
conf = configuration_data()
conf.set('FARO_HAVE_C23_ATTRS', have_attrs ? 1 : 0)
configure_file(output: 'faro_config.h', configuration: conf)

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
inc_build = include_directories('.')

core_sources = files(
  'src/event/loop.c',
  'src/boot/boot.c',
  'src/boot/boot_probe.c',
  'src/event/reap.c',
  'src/core/service.c',
  'src/core/spawn.c',
  'src/core/pidref.c',
  'src/log/log.c',
)

# C++ side of the core: unit model and parsing, diagnostics, IPC payloads.
cpp_core_sources = files(
  'src/unit/ini.cpp',
  'src/unit/unit.cpp',
  'src/unit/unit_util.cpp',
  'src/unit/unit_lines.cpp',
  'src/unit/unit_apply.cpp',
  'src/unit/unit_apply_values.cpp',
  'src/ipc/json.cpp',
  'src/manager/cgroup.cpp',
  'src/manager/control_util.cpp',
  'src/manager/notify.cpp',
  'src/manager/timer.cpp',
  'src/manager/socket.cpp',
  'src/manager/events.cpp',
  'src/manager/timer_calendar.cpp',
)

faro_core = static_library('faro_core',
  core_sources + cpp_core_sources,
  include_directories: [inc_build, inc, inc_src],
  install: false,
)

core_dep = declare_dependency(
  link_with: faro_core,
  include_directories: [inc_build, inc, inc_src],
)

executable('faro',
  ['src/manager/main.cpp', 'src/manager/manager.cpp', 'src/manager/manager_commands.cpp',
   'src/manager/report.cpp', 'src/manager/spawn_host.cpp', 'src/manager/spawn_bg.cpp',
   'src/manager/spawn_start.cpp',
   'src/manager/spawn_restart.cpp', 'src/manager/spawn_stop.cpp',
   'src/manager/manager_util.cpp', 'src/manager/enable.cpp',
   'src/manager/device.cpp',
   'src/manager/mount_common.cpp', 'src/manager/mount.cpp', 'src/manager/mount_fstab.cpp',
   'src/manager/swap.cpp',
   'src/env/detect.cpp',
   'src/manager/control.cpp', 'src/manager/control_commands.cpp',
   'src/manager/control_binary.cpp'],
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
  if fs.is_dir('tests')
    subdir('tests')
  else
    warning('tests=true but tests/ is not present in this source tree; skipping')
  endif
endif
