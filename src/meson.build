core_sources = files(
  'boot/stage.c',
  'boot/sys.c',
  'boot/virt.c',
  'boot/internal.c',
  'boot/fstab.c',
  'boot/mounts.c',
  'boot/fsck.c',
  'boot/ids.c',
  'boot/leftover.c',
  'boot/leftover-proc.c',
  'boot/scope.c',
  'boot/final.c',
  'boot/seed.c',
  'boot/shutdown.c',
  'control/protocol.c',
  'control/server.c',
  'control/commands.c',
  'core/clock.c',
  'core/loop.c',
  'core/loop-timer.c',
  'core/alloc.c',
  'log/log.c',
  'service/deps.c',
  'service/loading.c',
  'service/mgenv.c',
  'service/output.c',
  'service/proc.c',
  'service/state.c',
  'service/stop-all.c',
  'service/deadlines.c',
  'service/notify.c',
  'service/socket.c',
  'service/timer.c',
  'service/after-stop.c',
  'service/supervise.c',
  'service/units.c',
  'unit/cmdline.c',
  'unit/config.c',
  'unit/field.c',
  'unit/graph.c',
  'unit/ini.c',
  'unit/install.c',
  'unit/load.c',
  'unit/kind.c',
  'unit/value.c',
  'unit/calendar.c',
  'unit/calendar-format.c',
  'unit/calendar-weekday.c',
  'unit/calendar-next.c',
  'util/env.c',
  'util/file.c',
  'util/ring.c',
  'util/str.c',
  'util/strerror.c',
)

all_sources = core_sources + files('main/main.c', '../tools/check.c', '../tools/ctl.c')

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
  'main/late.c',
  line_limit,
  include_directories: inc,
  link_with: libhelmsman_core,
  install: true)

# Same loader as PID 1, so "passes the checker" means "PID 1 would accept it".
helmsman_ctl = executable('helmsmanctl',
  '../tools/ctl.c',
  line_limit,
  include_directories: inc,
  link_with: libhelmsman_core,
  install: true)

helmsman_check = executable('helmsman-check',
  '../tools/check.c',
  line_limit,
  include_directories: inc,
  link_with: libhelmsman_core,
  install: true)
