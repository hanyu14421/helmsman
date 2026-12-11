"""Write a newc (SVR4) cpio archive from a directory -- the initramfs format.

The kernel unpacks this before it runs init, so it is how a guest gets a
static binary and a handful of modules without a libc or a package manager.
Written by hand because the build host has no cpio(1); the format is a fixed
110-byte ASCII header per entry.

    python3 tools/mkcpio.py <source-dir> <output.cpio>
"""

import os
import stat
import sys

MAGIC = "070701"


def _pad4(n):
    return b"\0" * ((4 - n % 4) % 4)


def _entry(name, data, mode, ino, nlink=1):
    name_b = name.encode() + b"\0"
    header = MAGIC
    for field in (ino, mode, 0, 0, nlink, 0, len(data), 0, 0, 0, 0,
                  len(name_b), 0):
        header += "%08X" % field
    return (header.encode() + name_b + _pad4(110 + len(name_b)) + data +
            _pad4(len(data)))


def write_tree(src, out_path):
    entries = []
    for dirpath, dirs, files in os.walk(src):
        dirs.sort()
        rel = os.path.relpath(dirpath, src)
        entries.append(("." if rel == "." else rel, dirpath))
        for name in sorted(files):
            entries.append((os.path.relpath(os.path.join(dirpath, name), src),
                            os.path.join(dirpath, name)))

    with open(out_path, "wb") as out:
        ino = 1
        for name, path in entries:
            st = os.lstat(path)
            if stat.S_ISDIR(st.st_mode):
                out.write(_entry(name, b"", stat.S_IFDIR | 0o755, ino))
            elif stat.S_ISLNK(st.st_mode):
                out.write(_entry(name, os.readlink(path).encode(),
                                 stat.S_IFLNK | 0o777, ino))
            else:
                with open(path, "rb") as handle:
                    # The file type bits matter: newc with a bare 0755 is not a
                    # regular file, and the kernel silently skips it.
                    out.write(_entry(name, handle.read(), st.st_mode, ino))
            ino += 1
        out.write(_entry("TRAILER!!!", b"", 0, 0))


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit("usage: mkcpio.py <source-dir> <output.cpio>")
    write_tree(sys.argv[1], sys.argv[2])
