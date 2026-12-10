#!/usr/bin/env python3
"""Fail the build when any source file exceeds the hard line limit.

DESIGN 3.4: 700 lines hard, 500 soft. Soft is a review smell, not an error.
Attached to the meson build so `ninja` catches it, not only CI.
"""
import sys

LIMIT = 700

def main(argv):
    if len(argv) < 3:
        print("usage: check-line-limit.py STAMP FILE...", file=sys.stderr)
        return 2

    stamp = argv[1]
    failures = 0
    for path in argv[2:]:
        try:
            with open(path, "r", encoding="utf-8", errors="replace") as handle:
                count = sum(1 for _ in handle)
        except OSError as exc:
            print(f"line-limit: cannot read {path}: {exc}", file=sys.stderr)
            failures += 1
            continue
        if count > LIMIT:
            print(f"line-limit: {path} has {count} lines, limit is {LIMIT}",
                  file=sys.stderr)
            failures += 1

    if failures:
        print("line-limit: split the file along a real responsibility boundary",
              file=sys.stderr)
        return 1

    with open(stamp, "w", encoding="utf-8") as handle:
        handle.write("ok\n")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
