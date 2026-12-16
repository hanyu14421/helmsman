#!/usr/bin/env python3
"""Every source file a meson.build names must exist where meson looks for it.

Why this is a check and not a habit: the build runs in a working copy, and a
working copy can hold files that were never committed -- another session's work,
or your own `git stash` half-restored. Meson finds them, the build is green, and
the file list is committed without them. CI then runs the same meson.build in a
checkout that has only what git has, and every job dies in setup with "File ...
does not exist", which reads like a broken checkout rather than a file list that
names something nobody has.

It caught nothing when it was written; it exists because a commit did exactly
that: `src/meson.build` gained a line for boot/fstab-units.c from a session that
had the file, and the tree did not. Locally the build was green. Nothing in
tests/ can see this class of mistake, because tests are what runs after meson
has already agreed the files are there.
"""
import os
import re
import sys

SOURCE = re.compile(r"'([^']+\.(?:c|h))'")
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SKIP = {'.git', 'build', 'build-n2', 'build-c18', 'build-asan', 'build-cov',
        'subprojects'}


def build_files():
    for base, dirs, files in os.walk(ROOT):
        dirs[:] = [d for d in dirs if d not in SKIP and not d.startswith('build-')]
        if 'meson.build' in files:
            yield os.path.join(base, 'meson.build')


def main():
    bad = 0
    named = 0
    for path in sorted(build_files()):
        here = os.path.dirname(path)
        for lineno, line in enumerate(open(path, encoding='utf-8'), 1):
            # configure_file() names an output that meson will write, not a file
            # that has to be committed.
            if 'configure_file' in line or 'output:' in line or 'input:' in line:
                continue
            for name in SOURCE.findall(line):
                named += 1
                # A unit is free to spell a header the way the compiler will see
                # it (`helmsman/compat.h`), so the include roots count too.
                places = [os.path.join(here, name), os.path.join(ROOT, name),
                          os.path.join(ROOT, 'include', name),
                          os.path.join(ROOT, 'src', name)]
                if not any(os.path.exists(p) for p in places):
                    print('%s:%d: %s is named here but is not in the tree'
                          % (os.path.relpath(path, ROOT), lineno, name))
                    bad += 1
    if bad:
        print('%d named source(s) missing' % bad)
        return 1
    print('every named source exists (%d names)' % named)
    return 0


if __name__ == '__main__':
    sys.exit(main())
