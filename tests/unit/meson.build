unit_tests = {
  'loop': files('test-loop.c'),
  'log': files('test-log.c'),
  'clock': files('test-clock.c'),
}

foreach name, sources : unit_tests
  exe = executable('test-' + name,
    sources,
    include_directories: inc,
    link_with: libhelmsman_core)
  test(name, exe, timeout: 120, suite: 'unit')
endforeach
