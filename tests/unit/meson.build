unit_tests = {
  'loop-timer': {'src': files('test-loop-timer.c')},
  'loop-fd': {'src': files('test-loop-fd.c')},
  'loop-defer': {'src': files('test-loop-defer.c')},
  # Allocation failure paths need the calloc wrapper from the linker.
  'loop-lifecycle': {'src': files('test-loop-lifecycle.c'), 'fault': true},
  'clock': {'src': files('test-clock.c')},
  'log': {'src': files('test-log.c')},
  'strerror': {'src': files('test-strerror.c')},
}

foreach name, spec : unit_tests
  link_args = []
  libs = [hs_test_lib, libhelmsman_core]

  if spec.get('fault', false)
    libs += hs_fault_lib
    link_args += ['-Wl,--wrap=calloc']
  endif

  exe = executable('test-' + name,
    [spec['src'], line_limit_tests],
    include_directories: [inc, tests_inc],
    link_with: libs,
    link_args: link_args)
  test(name, exe, timeout: 120, suite: 'unit')
endforeach
