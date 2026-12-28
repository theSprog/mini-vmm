"""按 begin 标记切分 guest_run 的程序输出；runner 本身的诊断走 stderr。"""

from pathlib import Path

from vmtest import Failed, Proc, Suite


def part(path: Path, tag: str) -> str:
    lines = path.read_text(errors="replace").splitlines()
    marker = f"begin {tag}"
    if lines.count(marker) != 1:
        raise Failed(f"{path}: expected one {marker!r}")
    start = lines.index(marker) + 1
    for i in range(start, len(lines)):
        if lines[i].startswith("begin "):
            return "\n".join(lines[start:i])
    raise Failed(f"{path}: no end marker after {marker!r}")


def transcript(t: Suite, w: Path, title: str, guest: str, tag: str, expected: str,
               first: Proc | None = None) -> None:
    with t.case(title) as c:
        if first:
            first.wait(180)
        c.eq("output", part(w / guest / "output.log", tag), expected)


# 最后检查 guest 的总结果，让具体出错的步骤先报出来。
def finished(t: Suite, guest: str, proc: Proc) -> None:
    with t.case(f"{guest}: the guest finished and its kernel printed no report") as c:
        c.eq("exit code", proc.wait(180), 0)
        c.match(proc.err, r"^guest-run: verdict=pass exit=0 results=")
