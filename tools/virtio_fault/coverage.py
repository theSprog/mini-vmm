#!/usr/bin/env python3
"""coverage.py — 列出几次 virtio_fault.py 运行里，驱动的哪些代码一次也没有执行。见 --help。"""
import argparse
import base64
import collections
import glob
import io
import json
import os
import re
import subprocess
import sys
import tarfile
import tempfile

DESCRIPTION = """\
Say which lines of the drivers never ran in some virtio_fault.py runs. The
kernel must have been built with gcov for them, e.g.:

  tools/virtio_fault/variant_kernel.sh --base guest-kernel-debug --out build/variants/gcov \\
      --gcov virtio_blk
  tools/virtio_fault/virtio_fault.py blk --kernel build/variants/gcov --results DIR
  tools/virtio_fault/coverage.py --kernel build/variants/gcov --source SRC DIR

A guest that crashed or hung could not report its counts, so run the cells that
do that apart from the others."""


def unpack(results, directory):
    """每次启动的输出里有一份 tar。返回 [(.gcda 的路径, 它在构建目录里的绝对路径)]。"""
    found = []
    for log in sorted(glob.glob(os.path.join(results, "boot*", "output.log"))):
        with open(log, errors="replace") as f:
            m = re.search(r"^gcov begin\n(.*?)^gcov end$", f.read(), re.S | re.M)
        if not m:
            print("coverage: no counts in %s" % log, file=sys.stderr)
            continue
        where = tempfile.mkdtemp(dir=directory)
        with tarfile.open(fileobj=io.BytesIO(base64.b64decode(m[1]))) as tar:
            tar.extractall(where, filter="data")
        for path in glob.glob(where + "/**/*.gcda", recursive=True):
            found.append((path, "/" + os.path.relpath(path, where)))
    return found


def count(gcda, original, kernel, totals, functions):
    """把一个 .gcda 的行计数加进 totals[源文件][行号]。.gcno 在这次编译改过的那层目录里。"""
    base = os.path.basename(original)[:-5]
    notes = [n for n in glob.glob(kernel + "/obj/**/%s.gcno" % base, recursive=True)
             if original.endswith(n[len(kernel + "/obj"):-5] + ".gcda")]
    if not notes:
        return
    link = gcda[:-5] + ".gcno"
    if not os.path.exists(link):
        os.symlink(os.path.abspath(notes[0]), link)
    out = subprocess.run(["gcov", "--json-format", "--stdout", gcda], capture_output=True,
                         cwd=os.path.dirname(gcda))
    if out.returncode:
        raise RuntimeError(out.stderr.decode())
    for document in out.stdout.splitlines():
        for file in json.loads(document)["files"]:
            if not file["file"].endswith(".c"):
                continue
            for line in file["lines"]:
                totals[file["file"]][line["line_number"]] += line["count"]
            for fn in file["functions"]:
                functions[file["file"]][fn["start_line"]] = fn["name"]


def report(path, lines, functions, source):
    missing = sorted(n for n, c in lines.items() if not c)
    name = path.split("/linux-guest/")[-1]
    print("%s: %d of %d lines ran" % (name, len(lines) - len(missing), len(lines)))
    try:
        with open(path if os.path.isabs(path) else os.path.join(source, path)) as f:
            text = f.read().splitlines()
    except OSError:
        text = []
    starts = sorted(functions)
    for start, end in zip(starts, starts[1:] + [1 << 30]):
        body = [n for n in lines if start <= n < end]
        gone = [n for n in missing if start <= n < end]
        if not gone:
            continue
        if len(gone) == len(body):
            print("  %s: never called" % functions[start])
            continue
        print("  %s:" % functions[start])
        for n in gone:
            print("    %5d %s" % (n, text[n - 1].strip() if n <= len(text) else ""))


def main():
    p = argparse.ArgumentParser(description=DESCRIPTION,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--kernel", required=True, metavar="DIR", help="what variant_kernel.sh built")
    p.add_argument("--source", required=True, metavar="DIR", help="its source tree")
    p.add_argument("--file", action="append", default=[], metavar="NAME",
                   help="only source files whose path contains NAME, may be repeated")
    p.add_argument("results", nargs="+", metavar="DIR", help="virtio_fault.py --results")
    args = p.parse_args()
    totals = collections.defaultdict(collections.Counter)
    functions = collections.defaultdict(dict)
    with tempfile.TemporaryDirectory(prefix="gcov-") as directory:
        for results in args.results:
            for gcda, original in unpack(results, directory):
                count(gcda, original, os.path.abspath(args.kernel), totals, functions)
    if not totals:
        sys.exit("coverage: no counts found, was the kernel built with gcov?")
    for path in sorted(totals):
        if not args.file or any(name in path for name in args.file):
            report(path, totals[path], functions[path], args.source)


if __name__ == "__main__":
    main()
