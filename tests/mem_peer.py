#!/usr/bin/env python3
"""Act as a second process sharing a running VMM's guest RAM.

Finds the guest RAM memfd among /proc/PID/fd, maps it MAP_SHARED, looks for
the page whose whole content is MARKER followed by zero bytes, and overwrites
the start of that page with REPLACEMENT. A guest that wrote MARKER into a
fresh tmpfs file sees REPLACEMENT when it reads the file back, which proves
the mapping is the guest's RAM and not a copy.

Output (one line):
  MEMPEER ok offset=0x... pages=1     exactly one matching page, rewritten
  MEMPEER error: ...                  no memfd, no match or several matches
Exit status: 0 on ok, 1 on error.

EXAMPLE
  tests/mem_peer.py "$VMM_PID" MB42000126Z PEER
"""
import argparse
import mmap
import os
import sys

FD_PREFIX = "/memfd:guest-ram"
PAGE = 4096


def find_ram_fd(pid):
    d = f"/proc/{pid}/fd"
    for name in os.listdir(d):
        try:
            if os.readlink(f"{d}/{name}").startswith(FD_PREFIX):
                return f"{d}/{name}"
        except OSError:
            continue
    return None


def data_ranges(fd, size):
    """Yield (start, end) of the parts of the file that hold pages.

    Reading a hole through a mapping would allocate a page in shmem, so the
    search only visits data. Filesystems without SEEK_DATA support report
    the whole file as data, which is still correct."""
    off = 0
    while off < size:
        try:
            start = os.lseek(fd, off, os.SEEK_DATA)
        except OSError:
            return
        end = os.lseek(fd, start, os.SEEK_HOLE)
        yield start, end
        off = end


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("pid", type=int, help="VMM process id")
    p.add_argument("marker", help="text the guest wrote at the start of a fresh page")
    p.add_argument("replacement", help="text written over the start of that page")
    a = p.parse_args()

    path = find_ram_fd(a.pid)
    if not path:
        print(f"MEMPEER error: no {FD_PREFIX} among /proc/{a.pid}/fd")
        return 1
    want = a.marker.encode().ljust(PAGE, b"\0")
    fd = os.open(path, os.O_RDWR)
    try:
        size = os.fstat(fd).st_size
        hits = []
        for start, end in data_ranges(fd, size):
            for off in range(start - start % PAGE, end, PAGE):
                if os.pread(fd, PAGE, off) == want:
                    hits.append(off)
        if len(hits) != 1:
            print(f"MEMPEER error: {len(hits)} pages hold the marker, want 1")
            return 1
        with mmap.mmap(fd, size, mmap.MAP_SHARED) as m:
            rep = a.replacement.encode()
            m[hits[0]:hits[0] + len(rep)] = rep
    finally:
        os.close(fd)
    print(f"MEMPEER ok offset={hits[0]:#x} pages=1")
    return 0


if __name__ == "__main__":
    sys.exit(main())
