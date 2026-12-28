"""磁盘测试的 host 一侧：镜像内容和文件系统由 VMM 以外的程序核对。"""
import hashlib
from pathlib import Path

from vmtest import Case, Failed, Suite, host


def sha_file(path: Path, size: int | None = None) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while size is None or size > 0:
            chunk = f.read(1 << 20 if size is None else min(size, 1 << 20))
            if not chunk:
                if size:
                    raise Failed(f"{path}: short read, missing {size} bytes")
                break
            h.update(chunk)
            if size is not None:
                size -= len(chunk)
    return h.hexdigest()


def check_upload(c: Case, image: Path, guest_sha: str, size: int) -> None:
    # debugfs 找不到文件也能返回 0，必须核对取出来的文件本身。
    up = image.with_suffix(".upload")
    host("debugfs", "-R", f"dump /up {up}", image)
    c.eq("bytes written", up.stat().st_size, size)
    c.eq("file extracted on host", sha_file(up), guest_sha)
    host("e2fsck", "-fn", image)


def root_image(t: Suite, marker: str) -> Path:
    rootfs = t.work / "rootfs"
    rootfs.mkdir()
    # dev/console 是字符设备，非 root 解不出来；根文件系统上的 /dev 由
    # CONFIG_DEVTMPFS_MOUNT 在挂根之后自动挂上 devtmpfs。
    host("bash", "-o", "pipefail", "-c",
         """cd "$1" && zcat "$2" | cpio -idm --quiet -f './dev/console'""",
         "_", rootfs, Path(t.paths.initrd).resolve())
    (rootfs / "disk-root").write_text(marker + "\n")
    root = t.work / "root.img"
    host("mke2fs", "-q", "-F", "-t", "ext2", "-d", rootfs, root, "64M")
    return root
