"""从测试输出里解析 KTAP/TAP 结果行，并对比两次运行。

只认 "ok" / "not ok" 行。用例按从根到叶的描述路径配对，不按编号：某个用例提前退出时
后面的编号会整体错位。嵌套结果用行首的缩进或 "# " 前缀表示，并且排在父用例的结果行
之前。
"""

import re

_RESULT = re.compile(
    r"^(?P<prefix>(?:# |\s)*)(?P<status>ok|not ok)\b\s*(?:\d+(?=\s|$))?\s*(?:- )?(?P<rest>.*)$")


def parse(text):
    """返回 {描述路径: "ok" | "not ok" | "skip"}。"""
    pending = []    # (深度, 描述, 状态, 子节点)
    for line in text.splitlines():
        m = _RESULT.match(line.rstrip("\r"))
        if not m:
            continue
        desc, _, directive = m["rest"].partition("#")
        status = m["status"]
        if directive.strip().upper().startswith("SKIP"):
            status = "skip"
        depth = len(m["prefix"])
        children = []
        while pending and pending[-1][0] > depth:
            children.append(pending.pop())
        desc = re.sub(r"\b0x[0-9a-f]+\b", "0xN", desc.strip())
        pending.append((depth, desc, status, children[::-1]))
    results = {}
    _flatten(pending, (), results)
    return results


def _flatten(nodes, parent, results):
    seen = {}
    for _, desc, status, children in nodes:
        seen[desc] = seen.get(desc, 0) + 1
        name = desc if seen[desc] == 1 else "%s #%d" % (desc, seen[desc])
        path = parent + (name,)
        results[path] = status
        _flatten(children, path, results)


def compare(baseline, events):
    """基线里通过、事件轮没通过的用例。返回 (新增失败, 新增跳过)，元素是可读的名字。"""
    failed, skipped = [], []
    for path, status in baseline.items():
        if status != "ok":
            continue
        now = events.get(path)
        name = " / ".join(path)
        if now is None:
            failed.append(name + " (no result)")
        elif now == "not ok":
            failed.append(name)
        elif now == "skip":
            skipped.append(name)
    return failed, skipped
