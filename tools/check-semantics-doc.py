#!/usr/bin/env python3
"""The dialect table in DESIGN must name exactly the keys field.c marks.

Why this is a check and not a habit: the first audit of this tree found two
sentences in DESIGN that were simply wrong about the code -- `Requires=` was
described as "the same as systemd" (systemd also stops the requiring unit when
the required one is stopped, ours does not) and `Wants=` as "waits for the start
attempt" (it does not wait). Neither was a design mistake; both were drift. A
document that can say anything is a document that will.

So the authority moved into the field table: a key whose meaning is not
systemd's carries an `origin` and one `diverges` sentence, printed verbatim by
`helmsman-check --fields`. DESIGN restates that table. This script compares the
two sets -- section, key and origin -- and fails on a key that is annotated in
one place and not the other, or whose origin disagrees. The sentences are not
compared: they are allowed to be worded differently for a reader, and the printed
one is the one that ships.

Exit status: 0 when the two agree, 1 when they do not, 2 when a file cannot be
read (which is also a failure -- a check that cannot see its inputs must not
report success).
"""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FIELD_C = os.path.join(ROOT, 'src', 'unit', 'field.c')
DESIGN = os.path.join(ROOT, 'docs', 'DESIGN.md')

ORIGINS = {
    'HS_FIELD_FROM_SYSTEMD': 'systemd',
    'HS_FIELD_FROM_DINIT': 'dinit',
    'HS_FIELD_OWN': 'own',
}

ROW = re.compile(r'^\|\s*\[([\w-]+)\]\s+([\w-]+)\s*\|\s*(systemd|dinit|own)\s*\|(.*)\|\s*$')


def fd_calls(text):
    """Yield the body of every FD(...) call, parens and quotes respected.

    A regex over a C initialiser is exactly the kind of thing that works until
    somebody quotes a ')': the helper strings in this table are full sentences,
    and one of them will grow a bracket. So walk the text instead.
    """
    # The table's entries are indented; `#define FD(` is not, and the macro
    # definition is the one call in this file that is not a key.
    for start_at in [m.end() for m in re.finditer(r'^    FD\(', text, re.M)]:
        i = start_at - 3
        j = i + 3
        depth = 0
        in_str = False
        start = j
        while j < len(text):
            c = text[j]
            if in_str:
                if c == '\\':
                    j += 2
                    continue
                if c == '"':
                    in_str = False
            elif c == '"':
                in_str = True
            elif c == '(':
                depth += 1
            elif c == ')':
                if depth == 0:
                    break
                depth -= 1
            j += 1
        yield text[start:j]


def field_table():
    try:
        text = open(FIELD_C, encoding='utf-8').read()
    except OSError as e:
        raise SystemExit('cannot read %s: %s' % (FIELD_C, e))
    out = {}
    for body in fd_calls(text):
        m = re.match(r'\s*"([^"]+)",\s*"([^"]+)"', body)
        if not m:
            raise SystemExit('FD( with no section/key pair: %r' % body[:60])
        section, key = m.group(1), m.group(2)
        found = [o for token, o in ORIGINS.items() if token in body]
        if len(found) != 1:
            raise SystemExit('key %s [%s] must name exactly one origin, found %r'
                             % (key, section, found))
        out[(section, key)] = found[0]
    return out


def design_table():
    try:
        lines = open(DESIGN, encoding='utf-8').read().splitlines()
    except OSError as e:
        raise SystemExit('cannot read %s: %s' % (DESIGN, e))
    out = {}
    for n, line in enumerate(lines, 1):
        m = ROW.match(line)
        if not m:
            continue
        section, key, origin, sentence = m.group(1), m.group(2), m.group(3), m.group(4)
        if not sentence.strip():
            raise SystemExit('%s:%d: row for [%s] %s has no sentence'
                             % (DESIGN, n, section, key))
        if (section, key) in out:
            raise SystemExit('%s:%d: [%s] %s appears twice'
                             % (DESIGN, n, section, key))
        out[(section, key)] = origin
    return out


def main():
    field = field_table()
    design = design_table()
    bad = 0
    for (section, key), origin in sorted(field.items()):
        if (section, key) not in design:
            print('error: [%s] %s carries diverges= in field.c but no row in '
                  'DESIGN 6.4' % (section, key))
            bad = 1
        elif design[(section, key)] != origin:
            print('error: [%s] %s is %s in field.c and %s in DESIGN 6.4'
                  % (section, key, origin, design[(section, key)]))
            bad = 1
    for (section, key), origin in sorted(design.items()):
        if (section, key) not in field:
            print('error: DESIGN 6.4 lists [%s] %s (%s) but field.c marks no '
                  'divergence there' % (section, key, origin))
            bad = 1
    if bad:
        return 1
    print('semantics: %d divergent key(s), field.c and DESIGN 6.4 agree'
          % len(field))
    return 0


if __name__ == '__main__':
    sys.exit(main())
