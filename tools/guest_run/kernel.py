"""被测内核：从 --kernel 给的路径找到镜像、配置和版本，启动前核对运行器需要的配置。"""

import os
import subprocess
from dataclasses import dataclass

# initramfs 里不装模块，所以每一项都必须编进内核
REQUIRED = {
    "base": ("PROC_FS", "SYSFS", "DEVTMPFS", "TMPFS", "BINFMT_ELF", "BLK_DEV_INITRD", "RD_GZIP",
             "SERIAL_8250_CONSOLE", "VIRTIO_PCI", "VSOCKETS", "VIRTIO_VSOCKETS",
             "NET_9P", "NET_9P_VIRTIO", "9P_FS"),
    "rootfs": ("VIRTIO_BLK", "EXT4_FS"),
    "balloon": ("VIRTIO_BALLOON",),
    "virtio-mem": ("VIRTIO_MEM",),
}


@dataclass
class Kernel:
    image: str
    config: str | None = None      # .config 的路径，找不到时 None
    release: str | None = None
    commit: str | None = None


def missing_options(config_text, features):
    """features 是 REQUIRED 里除 base 以外用到的键。返回缺的 CONFIG_ 名字。"""
    enabled = {line[:-2] for line in config_text.splitlines() if line.endswith("=y")}
    needed = ["base"] + [f for f in REQUIRED if f in features and f != "base"]
    return ["CONFIG_" + o for f in needed for o in REQUIRED[f] if "CONFIG_" + o not in enabled]


def _build_dir(image):
    directory = os.path.dirname(image)
    boot = os.path.join("arch", "x86", "boot")
    if directory.endswith(os.sep + boot):
        return directory[:-len(boot) - 1]
    return directory


def _read(path):
    try:
        with open(path) as f:
            return f.read().strip()
    except OSError:
        return None


def locate(path):
    """path 是内核构建目录或镜像文件。找不到镜像时 ValueError。"""
    path = os.path.abspath(path)
    if os.path.isdir(path):
        candidates = [os.path.join(path, "arch/x86/boot/bzImage"), os.path.join(path, "vmlinux")]
        image = next((c for c in candidates if os.path.isfile(c)), None)
        if not image:
            raise ValueError("no bzImage or vmlinux in %s" % path)
        build = path
    elif os.path.isfile(path):
        image, build = path, _build_dir(path)
    else:
        raise ValueError("no such kernel: %s" % path)
    kernel = Kernel(image)
    if os.path.isfile(os.path.join(build, ".config")):
        kernel.config = os.path.join(build, ".config")
    kernel.release = _read(os.path.join(build, "include/config/kernel.release"))
    # 树外构建目录里的 source 链接指回源码树，从它能知道是哪个提交
    source = os.path.join(build, "source")
    if os.path.isdir(source):
        head = subprocess.run(["git", "-C", source, "rev-parse", "HEAD"],
                              capture_output=True, text=True)
        if head.returncode == 0:
            kernel.commit = head.stdout.strip()
    return kernel
