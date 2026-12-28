"""Unix socket 和 AF_VSOCK 对端共用的双向传输判据。"""

from pathlib import Path

from disk_share import sha_file
from vmtest import RUN_TIMEOUT, TESTS, Case, Guest, Proc, Suite

PEER = TESTS / "vsock_peer.py"
XFER = 4 << 20


def listening(t: Suite, name: str, *args: object, timeout: float = RUN_TIMEOUT) -> Proc:
    p = t.start(name, PEER, *args)
    p.out.wait("^PEER-LISTENING", timeout=timeout)
    return p


def transfer(c: Case, g: Guest, addr: object, d: Path, down: Path, *,
             port: int = 5000, timeout: float = RUN_TIMEOUT) -> None:
    """Each end initiates one connection, carrying 4 MiB in both directions at once."""
    t = c.suite
    want = sha_file(down)
    g.run(f"dmesg -n 1; head -c {XFER} /dev/urandom > /tmp/up")
    up = g.sha_file("/tmp/up")
    guest_listens = g.start("vsock listen 5001 < /tmp/up > /tmp/down1")
    connect = t.start("connect", PEER, "connect", addr, 5001, "--send", down, "--recv", d / "up1")
    c.eq("connect exit code", connect.wait(), 0)
    guest_listens.wait()
    c.eq("download to a listening guest", g.sha_file("/tmp/down1"), want)
    c.eq("upload to the connecting host", sha_file(d / "up1"), up)

    serve = listening(t, "serve", "serve", addr, port, "--send", down, "--recv", d / "up2",
                      timeout=timeout)
    r = g.run(f"vsock connect 2 {port} < /tmp/up > /tmp/down2", check=False)
    c.eq("guest connect exit code", r.rc, 0)
    c.eq("serve exit code", serve.wait(timeout), 0)
    c.eq("download to a connecting guest", g.sha_file("/tmp/down2"), want)
    c.eq("upload to the listening host", sha_file(d / "up2"), up)
