#!/usr/bin/env python3
# tests/e2e/custom-virtio.py — 自己定义的 virtio 设备和它的 Linux 驱动：feature 协商、每种请求、等待和取消、与 host 共用一张表、解绑和模块重载之后状态正确
#
# 驱动在 host 上对着本项目钉住的内核现场编译，经共享目录交给 guest。判据是 kv_abi.h
# 规定的回答，逐行比较；许多线程同时使用时由 kvcheck 自己核对，见它的文件头。

import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from guest_transcript import finished, transcript
from vmtest import Suite

RUNNER = str(vmtest.ROOT / "tools" / "guest_run" / "guest_run.py")
KV_BUILD = str(vmtest.ROOT / "tools" / "guest" / "kv" / "build.sh")

COMMON_SH = r"""insmod ./virtio_kv.ko || exit 99
begin() { echo "begin $1"; }

# kv 参数...：运行 kvctl，把它的退出码接在输出后面
kv() {
    out=$(./kvctl "$@" 2>&1)
    echo "$out [$?]"
}

# asleep WHERE N：等到 N 个 kvctl 睡在驱动的那个地方。线程睡下没有信号，只能看它的栈，内核打印时
# 跳过调度器自己的函数，所以睡在 completion 上的线程，栈顶就是驱动
asleep() {
    until [ "$(for p in $(pidof kvctl); do head -n 1 /proc/$p/stack 2>/dev/null; done |
               grep -c "$1")" = "$2" ]; do sleep 0.05; done
}
IN_WAIT='\[virtio_kv\]'
FOR_ROOM=wait_woken
"""

REQUESTS_SH = r"""begin info
kv info
kv -d /dev/kv1 info
begin basic
kv get color
kv set color red
kv set color green
kv get color
kv set empty ''
kv get empty
kv del color
kv get color
kv del color
kv set color blue
begin compare
kv -i 4 set color grey
kv -i 0 set color grey
kv -i 5 set color white
kv -i 5 del color
kv -i 0 set size 9
kv -i 7 del size
begin list
for k in b a ab z; do ./kvctl set $k 1 > /dev/null; done
kv list
begin large
head -c 4096 /dev/urandom > /run/v
./kvctl set big - < /run/v
./kvctl -r get big | cmp - /run/v && echo same
cat /run/v /run/v | kv set big -
begin limited
kv -d /dev/kv1 set k v
kv -d /dev/kv1 -i 1 set k w
kv -d /dev/kv1 wait k 1
head -c 100 /dev/zero | tr '\0' x | kv -d /dev/kv1 set l -
kv -d /dev/kv1 set m "$(head -c 60 /dev/zero | tr '\0' x)"
kv -d /dev/kv1 set k wwww
kv -d /dev/kv1 list
begin capacity
grun-sync grow
until dmesg | grep -q 'capacity changed'; do sleep 0.05; done
dmesg | grep -o 'capacity changed.*'
kv -d /dev/kv1 info
kv -d /dev/kv1 set m v
begin host
grun-sync host
kv get from-host
kv get color
begin end
"""

WAITS_SH = r"""begin wake
./kvctl wait door > /run/w & p=$!
asleep $IN_WAIT 1
grun-sync open
wait $p; echo "$(cat /run/w) [$?]"
begin missed
kv wait door 0
begin deleted
./kvctl wait door 1 2> /run/w & p=$!
asleep $IN_WAIT 1
kv set window open
kv del door
wait $p; r=$?; echo "$(cat /run/w) [$r]"
begin signal
./kvctl wait door 2> /run/w & p=$!
asleep $IN_WAIT 1
kill -USR1 $p
wait $p; r=$?; echo "$(cat /run/w) [$r]"
grun-sync signalled

# waits 队列有 64 项，多出来的线程睡在驱动里等空位
many() {
    pids=
    for i in $(seq 70); do ./kvctl wait bell "$1" > /run/w.$i 2>&1 & pids="$pids $!"; done
    asleep $IN_WAIT 64
    asleep $FOR_ROOM 6
}
finish() {
    for p in $pids; do wait $p; echo "exit $?"; done > /run/codes
    sort /run/codes | uniq -c | sed 's/^ *//'
    cat /run/w.* | sort | uniq -c | sed 's/^ *//'
}
begin full
many 0
grun-sync full
kv get window
./kvctl set bell ding
finish
begin full-signal
many 3
kill -USR1 $pids
finish
grun-sync drained
begin full-unbind
many 3
basename /sys/bus/virtio/drivers/virtio_kv/virtio* > /run/id
cat /run/id > /sys/bus/virtio/drivers/virtio_kv/unbind
finish
grun-sync unbound
begin rebind
cat /run/id > /sys/bus/virtio/drivers/virtio_kv/bind
kv get bell
kv set bell dong
kv wait bell 3
begin end
"""

RELOAD_SH = r"""begin open
exec 3< /dev/kv0
rmmod virtio_kv 2>&1 | grep -o 'Resource temporarily unavailable'
v=$(basename /sys/bus/virtio/drivers/virtio_kv/virtio*)
echo $v > /sys/bus/virtio/drivers/virtio_kv/unbind
ls /dev/kv0 2>&1
rmmod virtio_kv 2>&1 | grep -o 'Resource temporarily unavailable'
exec 3<&-
rmmod virtio_kv; echo "[$?]"
cat /sys/bus/virtio/devices/$v/status
begin cycles
for i in $(seq 30); do
    insmod ./virtio_kv.ko && ./kvctl set round $i > /dev/null || echo "round $i failed"
    rmmod virtio_kv
done
insmod ./virtio_kv.ko
kv get round
begin gone
grep -c "$v-requests" /proc/interrupts
rmmod virtio_kv
grep -c "$v-requests" /proc/interrupts
ls /dev/kv* /sys/class/misc/kv* 2>/dev/null | wc -l
grun-sync gone
begin end
"""

# 每一轮 kvcheck 有几 MiB 的请求经过驱动，漏掉的内存会一直涨上去；第一轮让各种缓存先长到位
CHECK_SH = r"""unreclaimable() { sed -n 's/^SUnreclaim: *\([0-9]*\) kB/\1/p' /proc/meminfo; }
./kvcheck verify || exit
before=$(unreclaimable)
[ -n "$before" ] || exit 1
for i in 1 2 3 4; do ./kvcheck verify || exit; done
after=$(unreclaimable)
[ -n "$after" ] || exit 1
grown=$((after - before))
echo "slab grew by $grown kB"
[ $grown -lt 2048 ] && echo "nothing leaks"
timeout -s TERM 3 ./kvcheck load
"""

REQUESTS_EVENTS = """grow kv b capacity 33554432
host kv a set from-host hello
host kv a del color
host kv a list
"""

WAITS_EVENTS = """open info kv
open kv a set door open
signalled info kv
full info kv
drained info kv
unbound info kv
"""


def write_programs(p: Path) -> None:
    p.mkdir(parents=True, exist_ok=True)
    (p / "common.sh").write_text(COMMON_SH)
    for name, text in (("requests.sh", REQUESTS_SH), ("waits.sh", WAITS_SH),
                       ("reload.sh", RELOAD_SH), ("check.sh", CHECK_SH)):
        (p / name).write_text("#!/bin/sh\n. ./common.sh\n" + text)
        (p / name).chmod(0o755)


def start_guest(t: Suite, kdir: Path, programs: Path, results: Path, name: str,
                script: str, *args: object) -> vmtest.Proc:
    return t.start(name, "python3", RUNNER, "--kernel", kdir, "--programs", programs,
                   "--results", results / name, "--timeout", "60", *args,
                   "--", f"./{script}.sh")


def requests_cases(t: Suite, w: Path, proc: vmtest.Proc) -> None:
    t.head("one request at a time")
    transcript(t, w, "limits and features are what the command line asked for",
               "requests", "info", """\
max-key=256 max-value=4096 capacity=1048576 wait=on cas=on [0]
max-key=256 max-value=100 capacity=130 wait=off cas=off [0]""", first=proc)
    transcript(t, w, "SET, GET, DEL; the version goes on over a deleted key",
               "requests", "basic", """\
kvctl: NOENT [1]
version=1 [0]
version=2 [0]
version=2 value=green [0]
version=3 [0]
version=3 value= [0]
 [0]
kvctl: NOENT [1]
kvctl: NOENT [1]
version=4 [0]""")
    transcript(t, w, "IF_VERSION only acts on the version it names",
               "requests", "compare", """\
version=5 [0]
kvctl: MISMATCH version=5 [1]
version=6 [0]
kvctl: MISMATCH version=6 [1]
version=7 [0]
 [0]""")
    transcript(t, w, "NEXT walks the keys in byte order",
               "requests", "list", """\
a version=9
ab version=10
b version=8
color version=6
empty version=3
z version=11 [0]""")
    transcript(t, w, "the largest value arrives intact, a larger one is refused",
               "requests", "large", """\
version=12
same
kvctl: no answer: Message too long [3]""")
    transcript(t, w, "without the features the driver refuses; a full table keeps what it has",
               "requests", "limited", """\
version=1 [0]
kvctl: no answer: Operation not supported [3]
kvctl: no answer: Operation not supported [3]
kvctl: NOSPC [1]
kvctl: NOSPC [1]
version=2 [0]
k version=2 [0]""")
    transcript(t, w, "the driver learns of a new capacity",
               "requests", "capacity", """\
capacity changed to 33554432 bytes
max-key=256 max-value=100 capacity=33554432 wait=off cas=off [0]
version=3 [0]""")
    transcript(t, w, "the guest sees what the host changed",
               "requests", "host", """\
version=13 value=hello [0]
kvctl: NOENT [1]""")
    with t.case("the host sees what the guest changed") as c:
        log = (w / "requests" / "monitor.log").read_text(errors="replace")
        c.has(log, "ab version=10 value=1")
        c.has(log, "from-host version=13 value=hello")
        c.lacks(log, "color version")


def waits_cases(t: Suite, w: Path, proc: vmtest.Proc) -> None:
    t.head("waiting")
    transcript(t, w, "a change by the host wakes the guest", "waits", "wake", """\
version=1 value=open [0]""", first=proc)
    transcript(t, w, "a change made before the wait is not missed",
               "waits", "missed", """\
version=1 value=open [0]""")
    transcript(t, w, "deleting the key ends the wait, writing another key does not",
               "waits", "deleted", """\
version=2 [0]
 [0]
kvctl: NOENT [1]""")
    transcript(t, w, "a signal ends the wait", "waits", "signal",
               "kvctl: no answer: Interrupted system call [3]")
    transcript(t, w, "more waits than the queue holds: other requests go through, "
                     "one change ends all", "waits", "full", """\
version=2 value=open [0]
version=3
70 exit 0
70 version=3 value=ding""")
    transcript(t, w, "signals end the waits in the queue and those still waiting for room",
               "waits", "full-signal", """\
70 exit 3
70 kvctl: no answer: Interrupted system call""")
    transcript(t, w, "unbinding the driver ends both kinds",
               "waits", "full-unbind", """\
70 exit 3
70 kvctl: no answer: No such device""")
    transcript(t, w, "the table outlives the driver", "waits", "rebind", """\
version=3 value=ding [0]
version=4 [0]
version=4 value=dong [0]""")
    with t.case("the host saw the waits come and go") as c:
        log = (w / "waits" / "monitor.log").read_text(errors="replace")
        tails = [line.split(" waits ", 1)[1] for line in log.splitlines() if " waits " in line]
        c.eq("waits summary", tails, ["1", "0", "64", "0", "0"])


def reload_cases(t: Suite, w: Path, proc: vmtest.Proc) -> None:
    t.head("the driver goes away and comes back")
    transcript(t, w, "an open file keeps the module, not the device",
               "reload", "open", """\
Resource temporarily unavailable
ls: /dev/kv0: No such file or directory
Resource temporarily unavailable
[0]
0x00000001""", first=proc)
    transcript(t, w, "30 times loaded, used and unloaded", "reload", "cycles",
               "version=30 value=30 [0]")
    transcript(t, w, "unloading gives back the interrupts and the device node",
               "reload", "gone", """\
1
0
0""")


def check_cases(t: Suite, procs: dict[str, vmtest.Proc]) -> None:
    t.head("many threads at once")
    for name in ("check-pci", "check-mmio", "check-packed"):
        p = procs[name]
        with t.case(f"{name}: every answer is right, no memory leaks") as c:
            c.eq("exit code", p.wait(180), 0)
            c.match(p.out, r"^nothing leaks$")
            c.match(p.out, r" [1-9][0-9]* waits interrupted")


def auto_tests(t: Suite) -> None:
    t.setup()
    bzimage = Path(t.paths.bzimage) if t.paths.bzimage else None
    if bzimage is None or not bzimage.is_file():
        t.skip("custom-virtio", "no guest kernel, build one with tools/build_guest_kernel.sh")
        return
    kdir = bzimage.resolve().parents[3]
    w = t.work
    programs = w / "programs"
    programs.mkdir()

    with t.case("the driver compiles for the guest kernel without warnings") as c:
        done = subprocess.run([KV_BUILD, str(kdir), str(programs)], capture_output=True, text=True)
        c.eq(f"build exit code ({done.stderr})", done.returncode, 0)
        text = (programs / "build.log").read_text(errors="replace")
        c.true("build log has warnings", "warning:" not in text.lower())
        c.true("missing driver", (programs / "virtio_kv.ko").is_file())
    if c.bad:
        return

    write_programs(programs)
    (w / "requests.events").write_text(REQUESTS_EVENTS)
    (w / "waits.events").write_text(WAITS_EVENTS)
    (w / "reload.events").write_text("gone info kv\n")

    # 两个设备：kv0 是默认的，kv1 两个 feature 都关掉，上限很小
    batch1 = {
        "requests": start_guest(
            t, kdir, programs, w, "requests", "requests",
            "--events", w / "requests.events",
            "--device", "virtio-kv-pci,id=a",
            "--device", "virtio-kv-pci,id=b,wait=off,cas=off,max-value=100,capacity=130"),
        "waits": start_guest(t, kdir, programs, w, "waits", "waits",
                             "--events", w / "waits.events",
                             "--device", "virtio-kv-pci,id=a"),
        "reload": start_guest(t, kdir, programs, w, "reload", "reload",
                              "--events", w / "reload.events",
                              "--device", "virtio-kv-pci,id=a"),
    }
    for name, cases in (("requests", requests_cases), ("waits", waits_cases), ("reload", reload_cases)):
        cases(t, w, batch1[name])
        finished(t, name, batch1[name])

    batch2 = {
        "check-pci": start_guest(t, kdir, programs, w, "check-pci", "check", "--smp", "4",
                                 "--device", "virtio-kv-pci,id=a"),
        "check-mmio": start_guest(t, kdir, programs, w, "check-mmio", "check", "--smp", "4",
                                  "--device", "virtio-kv-mmio,id=a"),
        "check-packed": start_guest(t, kdir, programs, w, "check-packed", "check",
                                    "--smp", "4",
                                    "--device", "virtio-kv-pci,id=a,packed=on"),
    }
    check_cases(t, batch2)


def manual_guide() -> None:
    vmtest.guide(
        "the driver under legal but rare device timing, on a kernel with KASAN and lockdep",
        "tools/virtio_fault/virtio_fault.py kv",
        "0 failed; needs guest-kernel-debug/, see --help")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
