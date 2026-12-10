core_sources = files(
  'core/clock.c',
  'core/loop.c',
  'core/loop-timer.c',
  'core/alloc.c',
  'log/log.c',
  'util/strerror.c',
)

all_sources = core_sources + files('main/main.c')

# Hard limit from docs/DESIGN.md 3.4. It runs as part of the build, not as a
# separate CI-only step, so a local `ninja` catches it too.
check_line_limit = find_program('python3')
line_limit = custom_target('line-limit',
  input: all_sources,
  output: 'line-limit.stamp',
  command: [check_line_limit, files('../tools/check-line-limit.py'), '@OUTPUT@', '@INPUT@'])

libhelmsman_core = static_library('helmsman_core',
  core_sources,
  include_directories: inc)

helmsman = executable('helmsman',
  'main/main.c',
  line_limit,
  include_directories: inc,
  link_with: libhelmsman_core,
  install: true)
