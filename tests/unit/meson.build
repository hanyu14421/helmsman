unit_tests = {
  'loop-timer': {'src': files('test-loop-timer.c')},
  'loop-fd': {'src': files('test-loop-fd.c')},
  'loop-defer': {'src': files('test-loop-defer.c')},
  # Allocation failure paths replace the hs_alloc() seam at run time.
  'loop-lifecycle': {'src': files('test-loop-lifecycle.c'), 'fault': true},
  'clock': {'src': files('test-clock.c')},
  'log': {'src': files('test-log.c')},
  'strerror': {'src': files('test-strerror.c')},
  'loop-stress': {'src': files('test-loop-stress.c')},
  'ini': {'src': files('test-ini.c')},
  'load': {'src': files('test-load.c')},
  'sections': {'src': files('test-sections.c')},
  # Real mounts, in a namespace of the test's own; skips where mounting is
  # forbidden rather than stubbing the kernel's answer.
  'mount-unit-runtime': {'src': files('test-mount-unit-runtime.c')},
  # The same mounts, asked through the supervisor: a stop that arrives while
  # the kernel call is in flight has to be answered, not dropped.
  'mount-supervise': {'src': files('test-mount-supervise.c'),
                      'inc': include_directories('../../src/service')},
  # Shares the supervisor fixture: the event stream is what a subscriber sees.
  'helper': {'src': files('test-helper.c')},
  'announce': {'src': files('test-announce.c'),
               'inc': include_directories('../../src/service')},
  # The ceilings and refusals of the same layer, where one cannot be recorded.
  'deps-limits': {'src': files('test-deps-limits.c'),
                  'inc': include_directories('../../src/service')},
  'clone': {'src': files('test-clone.c')},
  'accept': {'src': files('test-accept.c')},
  'remain': {'src': files('test-remain.c')},
  'load-dirs': {'src': files('test-load-dirs.c')},
  'dirs': {'src': files('test-dirs.c'),
           'inc': include_directories('../../src/service')},
  'reload': {'src': files('test-reload.c'),
             'inc': include_directories('../../src/service')},
  'calendar': {'src': files('test-calendar.c')},
  # The bind helpers are internal to the supervisor, like the notify ones:
  # testing them means seeing src/service.
  'socket': {'src': files('test-socket.c'),
             'inc': include_directories('../../src/service')},
  'watchdog': {'src': files('test-watchdog.c'), 'fault': true,
               'inc': include_directories('../../src/service')},
  'socket-file': {'src': files('test-socket-file.c'),
                  'inc': include_directories('../../src/service')},
  'notify': {'src': files('test-notify.c'),
             'inc': include_directories('../../src/service')},
  'timer-runtime': {'src': files('test-timer-runtime.c'),
                    'inc': include_directories('../../src/service')},
  'timer': {'src': files('test-timer.c'),
            'inc': include_directories('../../src/service')},
  'str': {'src': files('test-str.c')},
  'ring': {'src': files('test-ring.c')},
  'catlog': {'src': files('test-catlog.c')},
  'state': {'src': files('test-state.c')},
  'cmdline': {'src': files('test-cmdline.c')},
  'virt': {'src': files('test-virt.c')},
  'stage': {'src': files('test-stage.c')},
  'sys': {'src': files('test-sys.c')},
  'shutdown': {'src': files('test-shutdown.c')},
  'scope': {'src': files('test-scope.c')},
  'scope-cgroup': {'src': files('test-scope-cgroup.c')},
  'adopt': {'src': files('test-adopt.c')},
  'leftover': {'src': files('test-leftover.c')},
  'final': {'src': files('test-final.c')},
  'ids': {'src': files('test-ids.c')},
  'fstab': {'src': files('test-fstab.c')},
  # S5.3's delegation, without a cgroup2: the line and what a kernel keeps.
  'cgroup-delegate': {'src': files('test-cgroup-delegate.c'),
                      'inc': include_directories('../../src/boot')},
  'mount-point': {'src': files('test-mount-point.c')},
  'mount-opt': {'src': files('test-mount-opt.c')},
  'mount-unit': {'src': files('test-mount-unit.c')},
  'bootutil': {'src': files('test-bootutil.c')},
  'file': {'src': files('test-file.c')},
  'supervise': {'src': files('test-supervise.c'),
                'inc': include_directories('../../src/service')},
  'graph': {'src': files('test-graph.c'), 'fault': true},
  'control': {'src': files('test-control.c')},
  'mgenv': {'src': files('test-mgenv.c')},
  'loading': {'src': files('test-loading.c'),
              'inc': include_directories('../../src/service')},
  'install': {'src': files('test-install.c')},
  'units': {'src': files('test-units.c')},
  'exec-stop': {'src': files('test-exec-stop.c')},
  'proc': {'src': files('test-proc.c')},
  # StandardInput=: the spawn contract from fd 0's side, with real children.
  'stdin': {'src': files('test-stdin.c')},
  'deps': {'src': files('test-deps.c')},
  'restart': {'src': files('test-restart.c')},
  'exit-status': {'src': files('test-exit-status.c')},
  'cred': {'src': files('test-cred.c')},
  'limit': {'src': files('test-limit.c')},
  'dialect': {'src': files('test-dialect.c')},
  'migrate': {'src': files('test-migrate.c')},
  'kill-mode': {'src': files('test-kill-mode.c')},
  'forking': {'src': files('test-forking.c'),
              'inc': include_directories('../../src/service')},
  # The framework's own verdicts: a skip that would have hidden a failure, an
  # assertion-free case, and the ordinary failure they are all measured against.
  'harness': {'src': files('test-harness.c')},
  'tune': {'src': files('test-tune.c')},
  'umask': {'src': files('test-umask.c')},
}

foreach name, spec : unit_tests
  libs = [hs_test_lib, libhelmsman_core]

  if spec.get('fault', false)
    libs += hs_fault_lib
  endif

  exe = executable('test-' + name,
    [spec['src'], line_limit_tests],
    include_directories: [inc, tests_inc] + spec.get('inc', []),
    link_with: libs)
  test(name, exe, timeout: 120, suite: 'unit',
    env: ['HS_NOTIFY_READY=' + notify_ready_helper.full_path()])
endforeach
