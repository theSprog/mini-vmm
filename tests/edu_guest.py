"""tests/edu_guest.py — 在 Arch guest 里编译并使用 edu 驱动的 e2e 共用步骤

驱动必须在 guest 里用镜像自带的 linux-headers 编译：树外模块的 vermagic 要和运行中
的内核一致，host 上没有那份内核的构建目录。源码经 debugfs 直接写进磁盘镜像的副本，
guest 一启动就在 /root/edu 里。

edu 必须是第一个 --device，落在 slot 1；INTA 按 VMM 的 swizzle 接到
16 + ((1 + 1 - 1) & 3) = GSI 17。用 t.arch_disk() 准备磁盘和 testagent，
自己选择 edu 和 ahci 的挂载顺序。

条件不满足时用 t.skip 说明缺什么，返回 None，调用方直接返回。
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
from pathlib import Path

import vmtest
from vmtest import Guest, Suite, host

EDU_SRC = vmtest.ROOT / "tools" / "guest" / "edu"
EDU_BDF = "0000:00:01.0"
EDU_INTX_GSI = 17


def prepare(t: Suite, name: str,
            files: dict[str, Path | bytes | str] | None = None) -> Guest | None:
    """Copy the Arch disk, put the edu driver and files in it, and boot it with edu first."""
    image = Path(os.environ.get("ARCH_IMAGE") or vmtest.ROOT / "arch-image")
    kernel, initrd, base = (image / f for f in ("vmlinuz-linux", "initramfs-linux.img",
                                                 "disk.img"))
    packages = image / "packages.txt"
    missing = [str(f) for f in (kernel, initrd, base, packages) if not f.is_file()]
    if missing:
        t.skip(name, f"{missing[0]} missing: run tools/build_arch_image.sh (needs network) "
                     "or set ARCH_IMAGE=/path")
        return None
    if not re.search(r"^linux-headers ", packages.read_text(), re.M):
        t.skip(name, f"{image} has no linux-headers: rerun tools/build_arch_image.sh "
                     "(the package list includes gcc, make, linux-headers)")
        return None
    if not shutil.which("debugfs"):
        t.skip(name, "debugfs missing (e2fsprogs)")
        return None

    disk, commands = t.arch_disk(name, base)
    uuid = host("blkid", "-p", "-o", "value", "-s", "UUID", disk).decode().strip()
    commands.append("mkdir /root/edu")
    sources = [EDU_SRC / "edu.c", EDU_SRC / "edu_ioctl.h", EDU_SRC / "eductl.c",
               EDU_SRC / "Makefile", vmtest.ROOT / "include" / "devices" / "pci" / "edu_regs.h"]
    for source in sources:
        commands.append(f"write {source} /root/edu/{source.name}")
    made = {"/root/edu"}
    for guest_path, content in (files or {}).items():
        parent = str(Path(guest_path).parent)
        if parent not in made:
            commands.append(f"mkdir {parent}")
            made.add(parent)
        if isinstance(content, (bytes, str)):
            tmp = t.work / Path(guest_path).name
            if isinstance(content, bytes):
                tmp.write_bytes(content)
            else:
                tmp.write_text(content)
            source = tmp
        else:
            source = content
        commands.append(f"write {source} {guest_path}")
    script = t.work / "debugfs.cmds"
    script.write_text("\n".join(commands) + "\n")
    done = subprocess.run(["debugfs", "-w", "-f", str(script), str(disk)],
                          capture_output=True, text=True)
    if done.returncode:
        tail = done.stderr.strip().splitlines()[-1] if done.stderr.strip() else "failed"
        t.skip(name, f"debugfs could not write the sources into {disk}: {tail}")
        return None

    # 两个 vCPU 让中断处理和发起 ioctl 的线程能落在不同的 CPU 上。
    return t.vmm(name, "--device", "edu", "--device", "ahci,drive=arch",
                 "--drive", f"id=arch,file={disk}", kernel=str(kernel), initrd=str(initrd),
                 append=f"root=UUID={uuid} rw", mem="1G", smp=2)
