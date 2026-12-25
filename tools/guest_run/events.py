"""同步点事件：events 文件的格式，和“命令真正做完了”怎么判断。

events 文件每行是 "点名 monitor命令"，# 开头是注释。guest 里的测试到达某个点时停住，
这里按顺序执行该点的命令，全部做完才放行，这样事件在测试里的位置每次都相同。

monitor 回 OK 只表示命令被接受。改 guest 内存的命令还要等到状态真的到位：VMM 没有完成
通知，只能查询 info 命令的状态（能直接检查的状态，不是估一个延迟）。
"""

import re
import time

POLL_INTERVAL = 0.05    # 两次查询 monitor 状态之间

_BALLOON = re.compile(r"^\s+\S+: target \d+ MiB, actual (\d+) MiB")
_VIRTIO_MEM = re.compile(r"^\s+(\S+): requested (\d+) MiB, plugged (\d+) MiB")


class StepError(Exception):
    pass


def parse(text):
    """返回 {点名: [命令的词列表, ...]}。格式不对时 ValueError。"""
    steps = {}
    for number, line in enumerate(text.splitlines(), 1):
        words = line.split("#", 1)[0].split()
        if not words:
            continue
        if len(words) < 2:
            raise ValueError("events line %d: expected 'POINT COMMAND...'" % number)
        point, command = words[0], words[1:]
        arity = {"balloon": 2, "virtio-mem": 3}.get(command[0])
        if arity and (len(command) != arity or not command[-1].isdigit()):
            raise ValueError("events line %d: bad '%s' command" % (number, command[0]))
        steps.setdefault(point, []).append(command)
    return steps


def _wait_until(monitor, query, done, deadline, what):
    while True:
        lines = monitor.command(query, _left(deadline), record=False)
        state = done(lines)
        if state is True or time.monotonic() >= deadline:
            monitor.record("\n".join(["mon> %s (last poll)" % query] + lines))
        if state is True:
            return
        if time.monotonic() >= deadline:
            raise StepError("%s did not complete: %s" % (what, state))
        time.sleep(POLL_INTERVAL)


def _left(deadline):
    return max(deadline - time.monotonic(), 1.0)


def _balloon(monitor, command, deadline):
    target = int(command[1])
    text = " ".join(command)

    def done(lines):
        actual = [int(m[1]) for m in map(_BALLOON.match, lines) if m]
        return True if actual and all(a == target for a in actual) else "; ".join(lines)

    monitor.command(text, _left(deadline))
    _wait_until(monitor, "info balloon", done, deadline, "'%s'" % text)


def _virtio_mem_state(lines, name):
    for m in filter(None, map(_VIRTIO_MEM.match, lines)):
        if m[1] == name:
            return int(m[2]), int(m[3])
    raise StepError("no virtio-mem device '%s'" % name)


def _virtio_mem(monitor, command, deadline, guest):
    name, target = command[1], int(command[2])
    text = " ".join(command)
    info = "info virtio-mem"
    _, before = _virtio_mem_state(monitor.command(info, _left(deadline)), name)
    total = guest.memtotal(_left(deadline)) if target > before else 0

    def done(lines):
        requested, plugged = _virtio_mem_state(lines, name)
        return True if requested == plugged == target else "; ".join(lines)

    monitor.command(text, _left(deadline))
    _wait_until(monitor, info, done, deadline, "'%s'" % text)
    # 插入时驱动先向设备申请（plugged 随即到位），之后才把内存交给内核上线，所以
    # 还要等 guest 里的 MemTotal 长到位。拔出时反过来，内存先离线再归还，查设备就够了
    if target > before:
        guest.wait_memtotal(total + (target - before) * 1024, _left(deadline))


def run_step(monitor, guest, commands, timeout):
    """执行一个同步点的全部命令。guest 要有 memtotal() 和 wait_memtotal()，单位 KiB。"""
    deadline = time.monotonic() + timeout
    for command in commands:
        if command[0] == "balloon":
            _balloon(monitor, command, deadline)
        elif command[0] == "virtio-mem":
            _virtio_mem(monitor, command, deadline, guest)
        else:
            monitor.command(" ".join(command), _left(deadline))
