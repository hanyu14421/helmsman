# libFuzzer targets. Clang only; enabled with -Dfuzz=true.
#
# The core library is rebuilt here with ASan and without the fuzzer runtime, so
# memory errors inside the library are caught, not just in the harness.

fuzz_san = ['-fsanitize=address,fuzzer-no-link', '-fno-omit-frame-pointer', '-g']
fuzz_link = ['-fsanitize=address,fuzzer']

libhelmsman_core_fuzz = static_library('helmsman_core_fuzz',
  core_sources,
  include_directories: inc,
  c_args: fuzz_san,
  pic: true)

fuzzers = ['clock', 'log-fields', 'ini', 'ctl']

foreach name : fuzzers
  executable('fuzz-' + name,
    files('fuzz-' + name + '.c'),
    include_directories: inc,
    link_with: libhelmsman_core_fuzz,
    c_args: fuzz_san,
    link_args: fuzz_link)
endforeach
