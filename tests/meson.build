tests_inc = include_directories('.')

# Every file under tests/ that carries code, so the 700-line rule covers the
# test suite exactly like it covers src/.
test_sources = files(
  'framework/hs_test.c',
  'framework/hs_test.h',
  'framework/fault.h',
  'framework/vclock.h',
  'framework/vclock.c',
  'framework/fault.c',
  'unit/test-loop-timer.c',
  'unit/test-loop-fd.c',
  'unit/test-loop-defer.c',
  'unit/test-loop-lifecycle.c',
  'unit/test-clock.c',
  'unit/test-log.c',
  'unit/test-strerror.c',
  'unit/test-loop-stress.c',
  'unit/test-ini.c',
  'unit/test-load.c',
  'unit/test-stdin.c',
  'unit/test-str.c',
  'unit/test-ring.c',
  'unit/test-catlog.c',
  'unit/test-state.c',

  'unit/test-file.c',
  'unit/test-supervise.c',
  'unit/test-graph.c',
  'unit/test-deps.c',
  'unit/test-control.c',
  'unit/test-mgenv.c',
  'unit/test-cmdline.c',
  'unit/test-loading.c',
  'unit/test-virt.c',
  'unit/test-stage.c',
  'unit/test-sys.c',
  'unit/test-fstab.c',
  'unit/test-cgroup-delegate.c',
  'unit/test-mount-point.c',
  'unit/test-mount-opt.c',
  'unit/test-mount-unit.c',
  'unit/test-bootutil.c',
  'integration/cgroup-scope.sh',
  'integration/fstab.sh',
  'integration/fstab-units.sh',
  'integration/mount-unit.sh',
  'integration/mount-async.sh',
  'integration/job-capacity.sh',
  'integration/activation.sh',
  'integration/list-done.sh',
  'integration/notify-replacement.sh',
  'integration/notify-user.sh',
  'integration/notify-twice.sh',
  'integration/accept-yes.sh',
  'integration/pull-in.sh',
  'integration/closure.sh',
  'integration/template-deps.sh',
  'integration/template-storm.sh',
  'integration/gate-stress.sh',
  'integration/mask-lifecycle.sh',
  'integration/ordering.sh',
  'integration/deps-stress.sh',
  'integration/slots.sh',
  'integration/env-file.sh',
  'integration/run-as-console.sh',
  'integration/list-shape.sh',
  'integration/activation-deps.sh',
  'integration/aux-pids.sh',
  'integration/adopt.sh',
  'integration/forking.sh',
  'integration/forking-policy.sh',
  'integration/boot.sh',
  'integration/catlog.sh',
  'integration/check.sh',
  'integration/cli.sh',
  'integration/control-cleanup.sh',
  'integration/control.sh',
  'integration/dep-failure.sh',
  'integration/dirs.sh',
  'integration/early-boot.sh',
  'integration/exec-pre.sh',
  'integration/exec-stop.sh',
  'integration/hangup.sh',
  'integration/kill-mode.sh',
  'integration/kill-signal.sh',
  'integration/limit.sh',
  'integration/power.sh',
  'integration/reload.sh',
  'integration/remain.sh',
  'integration/semantics.sh',
  'integration/migrate.sh',
  'integration/run-until-signal.sh',
  'integration/socket-activation.sh',
  'integration/socket-exec-failure.sh',
  'integration/socket-start-failure.sh',
  'integration/start-post.sh',
  'integration/stop-post.sh',
  'integration/stop-restart.sh',
  'integration/subscribe.sh',
  'integration/success-exit.sh',
  'integration/supervise.sh',
  'integration/timer-activation.sh',
  'integration/timer-clock.sh',
  'integration/timer-overdue.sh',
  'integration/timer-persistent.sh',
  'integration/chain.sh',
  'integration/trigger.sh',
  'integration/conflict.sh',
  'integration/trigger-cascade.sh',
  'integration/tune.sh',
  'integration/umask.sh',
  'integration/units-dir.sh',
  'integration/user.sh',
  'integration/wants-gate.sh',
  'integration/watchdog.sh',
  'fuzz/fuzz-clock.c',
  'fuzz/fuzz-log-fields.c',
  'fuzz/fuzz-ini.c',
  'fuzz/fuzz-ctl.c',
  'helpers/ignore-term.c',
  'helpers/notify-ready.c',
  'helpers/watchdog-ping.c',
  'helpers/limit-show.c',
  'helpers/tune-show.c',
  'helpers/rt-signal.c',
  'unit/test-accept.c',
  'unit/test-adopt.c',
  'unit/test-calendar.c',
  'unit/test-clone.c',
  'unit/test-cred.c',
  'unit/test-dirs.c',
  'unit/test-exec-stop.c',
  'unit/test-exit-status.c',
  'unit/test-final.c',
  'unit/test-ids.c',
  'unit/test-install.c',
  'unit/test-kill-mode.c',
  'unit/test-forking.c',
  'unit/test-harness.c',
  'unit/test-leftover.c',
  'unit/test-limit.c',
  'unit/test-load-dirs.c',
  'unit/test-notify.c',
  'unit/test-proc.c',
  'unit/test-reload.c',
  'unit/test-remain.c',
  'unit/test-restart.c',
  'unit/test-scope-cgroup.c',
  'unit/test-scope.c',
  'unit/test-shutdown.c',
  'unit/test-socket-file.c',
  'unit/test-socket.c',
  'unit/test-timer-runtime.c',
  'unit/test-timer.c',
  'unit/test-tune.c',
  'unit/test-umask.c',
  'unit/test-dialect.c',
  'unit/test-migrate.c',
  'unit/test-units.c',
  'unit/test-sections.c',
  'unit/test-mount-unit-runtime.c',
  'unit/test-mount-supervise.c',
  'unit/test-helper.c',
  'unit/test-announce.c',
  'unit/test-deps-limits.c',
  'unit/test-watchdog.c',
)

line_limit_tests = custom_target('line-limit-tests',
  input: test_sources,
  output: 'line-limit-tests.stamp',
  command: [check_line_limit, files('../tools/check-line-limit.py'), '@OUTPUT@', '@INPUT@'])

# A Ready=notify service needs a program that can say READY=1: the unit tests
# find it through HS_NOTIFY_READY rather than a hard-coded build path.
notify_ready_helper = executable('notify-ready',
  'helpers/notify-ready.c',
  line_limit_tests,
  include_directories: [inc, tests_inc])

subdir('framework')
subdir('unit')

if get_option('fuzz')
  if cc.get_id() != 'clang'
    error('fuzzing requires clang (libFuzzer)')
  endif
  subdir('fuzz')
endif

integration_env = environment()
integration_env.set('HELMSMAN_BIN', helmsman.full_path())

test('cli',
  find_program('integration/cli.sh'),
  args: [helmsman.full_path()],
  env: integration_env,
  timeout: 30)

test('check',
  find_program('integration/check.sh'),
  args: [helmsman_check.full_path(), meson.current_source_dir() / 'fixtures'],
  timeout: 30,
  suite: 'integration')

watchdog_ping_helper = executable('watchdog-ping',
  'helpers/watchdog-ping.c',
  line_limit_tests,
  include_directories: [inc, tests_inc])

ignore_term_helper = executable('ignore-term',
  'helpers/ignore-term.c',
  line_limit_tests,
  include_directories: [inc, tests_inc])

rt_signal_helper = executable('rt-signal',
  'helpers/rt-signal.c',
  line_limit_tests,
  include_directories: [inc, tests_inc])

tune_show_helper = executable('tune-show',
  'helpers/tune-show.c',
  line_limit_tests,
  include_directories: [inc, tests_inc])

limit_show_helper = executable('limit-show',
  'helpers/limit-show.c',
  line_limit_tests,
  include_directories: [inc, tests_inc])

test('power',
  find_program('integration/power.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path(),
         rt_signal_helper.full_path()],
  timeout: 60,
  suite: 'integration')

test('aux-pids',
  find_program('integration/aux-pids.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path(),
         rt_signal_helper.full_path()],
  timeout: 120,
  suite: 'integration')

test('adopt',
  find_program('integration/adopt.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 120,
  suite: 'integration')

test('forking',
  find_program('integration/forking.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 120,
  suite: 'integration')

test('forking-policy',
  find_program('integration/forking-policy.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 120,
  suite: 'integration')

test('fstab-units',
  find_program('integration/fstab-units.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 60,
  suite: 'integration')

test('template-deps',
  find_program('integration/template-deps.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 60,
  suite: 'integration')

test('template-storm',
  find_program('integration/template-storm.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 120,
  suite: 'integration')

test('gate-stress',
  find_program('integration/gate-stress.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 120,
  suite: 'integration')

test('chain',
  find_program('integration/chain.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 60,
  suite: 'integration')

test('trigger',
  find_program('integration/trigger.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 120,
  suite: 'integration')

test('conflict',
  find_program('integration/conflict.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 120,
  suite: 'integration')

test('trigger-cascade',
  find_program('integration/trigger-cascade.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 120,
  suite: 'integration')

test('wants-gate',
  find_program('integration/wants-gate.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 60, suite: 'integration')

test('watchdog',
  find_program('integration/watchdog.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path(),
         watchdog_ping_helper.full_path()],
  timeout: 120,
  suite: 'integration')

test('notify-user',
  find_program('integration/notify-user.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path(),
         notify_ready_helper.full_path()],
  timeout: 60, suite: 'integration')

test('notify-replacement',
  find_program('integration/notify-replacement.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 60, suite: 'integration')

test('notify-twice',
  find_program('integration/notify-twice.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path(),
         notify_ready_helper.full_path()],
  timeout: 120,
  suite: 'integration')

test('supervise',
  find_program('integration/supervise.sh'),
  args: [helmsman.full_path(), ignore_term_helper.full_path()],
  timeout: 120,
  suite: 'integration')

test('control-cleanup',
  find_program('integration/control-cleanup.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 60, suite: 'integration')

test('control',
  find_program('integration/control.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 60,
  suite: 'integration')

test('closure',
  find_program('integration/closure.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 120,
  suite: 'integration')

test('mask-lifecycle',
  find_program('integration/mask-lifecycle.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 120,
  suite: 'integration')

test('slots',
  find_program('integration/slots.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 180,
  suite: 'integration')

test('env-file',
  find_program('integration/env-file.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 120,
  suite: 'integration')

test('run-as-console',
  find_program('integration/run-as-console.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 120,
  suite: 'integration')

test('list-shape',
  find_program('integration/list-shape.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 120,
  suite: 'integration')

test('ordering',
  find_program('integration/ordering.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 120,
  suite: 'integration')

test('deps-stress',
  find_program('integration/deps-stress.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 180,
  suite: 'integration')

test('pull-in',
  find_program('integration/pull-in.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 60,
  suite: 'integration')

test('activation-deps',
  find_program('integration/activation-deps.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 60,
  suite: 'integration')

test('stop-post',
  find_program('integration/stop-post.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 60,
  suite: 'integration')

test('start-post',
  find_program('integration/start-post.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 60,
  suite: 'integration')

test('remain',
  find_program('integration/remain.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 60,
  suite: 'integration')

test('semantics',
  find_program('integration/semantics.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 120,
  suite: 'integration')

test('migrate',
  find_program('integration/migrate.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path(),
         helmsman_check.full_path()],
  timeout: 120,
  suite: 'integration')

test('accept-yes',
  find_program('integration/accept-yes.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 120,
  suite: 'integration')

test('exec-pre',
  find_program('integration/exec-pre.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 60,
  suite: 'integration')

test('exec-stop',
  find_program('integration/exec-stop.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 60,
  suite: 'integration')

test('units-dir',
  find_program('integration/units-dir.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 60,
  suite: 'integration')

test('dirs',
  find_program('integration/dirs.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path(),
         helmsman_check.full_path()],
  timeout: 60,
  suite: 'integration')

test('reload',
  find_program('integration/reload.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path(),
         rt_signal_helper.full_path()],
  timeout: 60,
  suite: 'integration')

test('dep-failure',
  find_program('integration/dep-failure.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 60,
  suite: 'integration')

# The only test that asks a .mount unit a question and gets a file system for
# an answer: the unit tests cover the words, this covers the mount(2) behind
# them, inside a private user+mount namespace so nothing outside is touched.
test('mount-unit',
  find_program('integration/mount-unit.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 60,
  suite: 'integration')

# The one test that can see a mount in flight: DeviceWait= makes the kernel call
# slow on purpose, so "mounting" is observable and a blocked manager would fail
# the status it asks for in the middle of it (DESIGN 10.0.3).
test('mount-async',
  find_program('integration/mount-async.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 60,
  suite: 'integration')

# A full job table is only reachable through clients that left, which is why the
# capacity boundary needs its own test: 33 abandoned operations, one refusal
# that must not touch the unit, one freed slot that must work again.
test('job-capacity',
  find_program('integration/job-capacity.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 120,
  suite: 'integration')

test('activation',
  find_program('integration/activation.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 120,
  suite: 'integration')

test('list-done',
  find_program('integration/list-done.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 120,
  suite: 'integration')

test('subscribe',
  find_program('integration/subscribe.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 60,
  suite: 'integration')

test('catlog',
  find_program('integration/catlog.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 60,
  suite: 'integration')

test('socket-exec-failure',
  find_program('integration/socket-exec-failure.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 90, suite: 'integration')

test('socket-start-failure',
  find_program('integration/socket-start-failure.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 90, suite: 'integration')

test('socket-activation',
  find_program('integration/socket-activation.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 60,
  suite: 'integration')

test('timer-activation',
  find_program('integration/timer-activation.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 60,
  suite: 'integration')

test('timer-clock',
  find_program('integration/timer-clock.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 120,
  suite: 'integration')

test('timer-overdue',
  find_program('integration/timer-overdue.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 60, suite: 'integration')

test('timer-persistent',
  find_program('integration/timer-persistent.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 60,
  suite: 'integration')

test('stop-restart',
  find_program('integration/stop-restart.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 60,
  suite: 'integration')

test('umask',
  find_program('integration/umask.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 60, suite: 'integration')

test('tune',
  find_program('integration/tune.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path(),
         tune_show_helper.full_path(), helmsman_check.full_path()],
  timeout: 60, suite: 'integration')

test('limit',
  find_program('integration/limit.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path(),
         limit_show_helper.full_path()],
  timeout: 60, suite: 'integration')

test('user',
  find_program('integration/user.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 60, suite: 'integration')

test('cgroup-scope',
  find_program('integration/cgroup-scope.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 60, suite: 'integration')

test('kill-mode',
  find_program('integration/kill-mode.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 60, suite: 'integration')

test('kill-signal',
  find_program('integration/kill-signal.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 60,
  suite: 'integration')

test('success-exit',
  find_program('integration/success-exit.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 60,
  suite: 'integration')

test('hangup',
  find_program('integration/hangup.sh'),
  args: [helmsman.full_path(), helmsman_ctl.full_path()],
  timeout: 60,
  suite: 'integration')

test('boot',
  find_program('integration/boot.sh'),
  args: [helmsman.full_path()],
  timeout: 60,
  suite: 'integration')

test('early-boot',
  find_program('integration/early-boot.sh'),
  args: [helmsman.full_path()],
  timeout: 60,
  suite: 'integration')

test('fstab',
  find_program('integration/fstab.sh'),
  args: [helmsman.full_path()],
  timeout: 60,
  suite: 'integration')

test('signal-shutdown',
  find_program('integration/run-until-signal.sh'),
  args: [helmsman.full_path()],
  env: integration_env,
  timeout: 30,
  suite: 'integration')
