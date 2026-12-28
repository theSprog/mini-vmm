"""tests/vmvdpa.py — 独占内核 vDPA 模拟器，直到使用它的 VMM 退出。"""

import os
from pathlib import Path

from vmtest import Suite, machine_lock

SETUP = "run 'sudo tools/setup_vdpa.sh' (devices vanish on reboot)"


def acquire(t: Suite, device: str) -> str | None:
    # 同一节点再打开会得到 EBUSY。先登记锁的清理，再启动 VMM，异常时也先结束进程再解锁。
    lock = machine_lock(device)
    t.on_exit(lock.close)
    for child in Path(f"/sys/bus/vdpa/devices/{device}").glob("vhost-vdpa-*"):
        node = Path("/dev") / child.name
        if os.access(node, os.R_OK | os.W_OK):
            return str(node)
    lock.close()
    return None
