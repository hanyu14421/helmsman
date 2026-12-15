project('helmsman', 'c',
  version: '0.1.0-dev',
  meson_version: '>=1.1.0',
  default_options: [
    'c_std=none',
    'warning_level=3',
    'b_ndebug=if-release',
    'default_library=static',
  ])

cc = meson.get_compiler('c')

# ---------------------------------------------------------------------------
# C standard: C23 when asked and available, C18 otherwise. The flag is probed
# rather than assumed: GCC 13 only knows -std=c2x, Clang 18 knows -std=c23.
# compat.h keys off __STDC_VERSION__ >= 202311L, so a compiler that accepts
# -std=c2x but is not fully C23 still takes the portable branch.
# ---------------------------------------------------------------------------
if get_option('c23')
  c_std_flag = []
  foreach flag : ['-std=c23', '-std=c2x']
    if cc.has_argument(flag)
      c_std_flag = [flag]
      break
    endif
  endforeach
  if c_std_flag.length() == 0
    error('c23 requested but this compiler accepts neither -std=c23 nor -std=c2x')
  endif
else
  c_std_flag = []
  foreach flag : ['-std=c18', '-std=c17']
    if cc.has_argument(flag)
      c_std_flag = [flag]
      break
    endif
  endforeach
endif
add_project_arguments(c_std_flag, language: 'c')

# ---------------------------------------------------------------------------
# Warnings. -Werror is the builtin `werror` option, not a custom flag.
# -Wconversion stays off on purpose: uid_t/gid_t/size_t mixing produces
# noise that hides real truncation.
# ---------------------------------------------------------------------------
add_project_arguments(
  cc.get_supported_arguments([
    '-Wmissing-prototypes',
    '-Wstrict-prototypes',
    '-Wold-style-definition',
    '-Wshadow',
    '-Wpointer-arith',
    '-Wcast-qual',
    '-Wwrite-strings',
    '-Wformat=2',
    '-Wformat-security',
    '-Wundef',
    '-Wvla',
    '-Wswitch-enum',
    '-Wno-unused-parameter',
  ]),
  language: 'c')

# ---------------------------------------------------------------------------
# Feature level. Deliberately _POSIX_C_SOURCE and nothing else: no _GNU_SOURCE,
# no _DEFAULT_SOURCE, no _BSD_SOURCE. Everything glibc hides behind those is
# either banned by policy (see docs/DESIGN.md 3.2) or has a portable spelling.
# ---------------------------------------------------------------------------
add_project_arguments('-D_POSIX_C_SOURCE=200809L', language: 'c')

# compat.h is force-included: a file that forgets the include still builds.
add_project_arguments('-include', 'helmsman/compat.h', language: 'c')

inc = include_directories('include', 'src')

# The 700-line limit (DESIGN 3.4) applies to every file we write, not only to
# the ones that get compiled: a header is exactly where a limit gets exceeded
# quietly, because nothing else looks at it.
header_sources = files(
  'include/helmsman/boot.h',
  'include/helmsman/calendar.h',
  'include/helmsman/clock.h',
  'include/helmsman/compat.h',
  'include/helmsman/control.h',
  'include/helmsman/cred.h',
  'include/helmsman/env.h',
  'include/helmsman/event.h',
  'include/helmsman/file.h',
  'include/helmsman/final.h',
  'include/helmsman/graph.h',
  'include/helmsman/install.h',
  'include/helmsman/kill-mode.h',
  'include/helmsman/leftover.h',
  'include/helmsman/log.h',
  'include/helmsman/loop.h',
  'include/helmsman/mount.h',
  'include/helmsman/proc.h',
  'include/helmsman/ring.h',
  'include/helmsman/rlimit.h',
  'include/helmsman/scope.h',
  'include/helmsman/service.h',
  'include/helmsman/shutdown.h',
  'include/helmsman/status-set.h',
  'include/helmsman/str.h',
  'include/helmsman/strerror.h',
  'include/helmsman/supervise.h',
  'include/helmsman/tune.h',
  'include/helmsman/unit.h',
)

conf = configuration_data()
conf.set_quoted('HS_VERSION', meson.project_version())
subdir('include')

if get_option('static_link')
  add_project_link_arguments('-static', language: 'c')
endif

subdir('src')

if get_option('tests')
  subdir('tests')
endif

summary({
  'version': meson.project_version(),
  'C standard flag': c_std_flag.length() > 0 ? c_std_flag[0] : 'default',
  'tests': get_option('tests'),
  'static link': get_option('static_link'),
}, section: 'helmsman')
