#!/usr/bin/env bash
# tests/e2e/virtio-fault-inject.sh — 每种 virtio 设备在慢、乱序、多余通知之下照常工作，经得起解绑、重新插上和挂起；工具能认出数据错误和卡死
#
# 用法：./tests/e2e/virtio-fault-inject.sh [-a|-m]
#
# 注入只在规范允许的范围内改变时机，所以判据是“什么都没坏”：内核没有报告，数据都对，注入停
# 止之后设备还能用。这种判据最怕检查本身没有在看，所以另外让设备违反规范，工具必须说不通过。
# 用的是本项目钉住的内核；在带 KASAN 的内核上、在每一次寄存器访问上逐个注入要跑很久，由
# tools/virtio_fault/virtio_fault.py 手动做。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"

TOOL="$ROOT/tools/virtio_fault/virtio_fault.py"
W="$ROOT/build/virtio-fault-test"
JOBS=4      # 每个 guest 4 个 vCPU、768 MiB

# run_tool NAME KIND 选项...：结果目录 $W/NAME，输出和退出码也放在里面
run_tool() {
    local name="$1"
    shift
    python3 "$TOOL" "$@" --kernel "$KDIR" --results "$W/$name" > "$W/$name.out" 2>&1 </dev/null
    echo "rc=$?" >> "$W/$name.out"
}

# show NAME：给 run_case 用，打印那一次的输出，退出码照旧
show() { sed '$d' "$1.out"; sed -n 's/^    kernel/&/p' "$1/summary.txt" 2>/dev/null; exit "$(sed -n 's/^rc=//p' "$1.out")"; }
export -f show

only() { local id; for id in "$@"; do printf -- '--only %s ' "$id"; done; }

# 数据检查程序自己：在 host 上对着文件跑，把内容改坏。swapped 是把一块换成下一块的内容，写入次数
# 和原来一样，只有核对块号才看得出来；torn 是后半块没有写进去
check_blkcheck() {
    cd "$1" && gcc -O1 -pthread -o blkcheck "$ROOT/tools/virtio_fault/guest/blkcheck.c" || return
    truncate -s 8M disk
    timeout -s TERM --preserve-status 1 ./blkcheck load disk state || return
    ./blkcheck verify disk state; echo "intact: $?"
    cat > spoil.py <<'EOF'
import array, shutil, sys
done = array.array("I", open("state", "rb").read())[::2]
block = next(i for i, times in enumerate(done) if times)
shutil.copy("good", "disk")
with open("disk", "r+b") as f:
    f.seek(4096 * block)
    words = array.array("Q", f.read(4096))
    if sys.argv[1] == "swapped":
        words = array.array("Q", [w + (1 << 32) for w in words])
    else:
        words[256:] = array.array("Q", bytes(2048))
    f.seek(4096 * block)
    f.write(words)
print("spoiled block", block)
EOF
    cp disk good
    python3 spoil.py swapped && ./blkcheck verify disk state; echo "swapped: $?"
    python3 spoil.py torn && ./blkcheck verify disk state; echo "torn: $?"
}

check_echocheck() {
    cd "$1" && gcc -O1 -pthread -o echocheck "$ROOT/tools/virtio_fault/guest/echocheck.c" || return
    cat > alter.py <<'EOF'
import socket, subprocess, sys, threading
alter = sys.argv[1] == "alter"
server = socket.create_server(("127.0.0.1", 0))
def echo(conn):
    total = 0
    try:
        while data := conn.recv(65536):
            if alter and total <= 5000 < total + len(data):
                data = bytearray(data)
                data[5000 - total] ^= 1
            total += len(data)
            conn.sendall(data)
    except OSError:
        pass    # hung up; a traceback written while Python exits would abort it
def accept():
    while True:
        threading.Thread(target=echo, args=(server.accept()[0],), daemon=True).start()
threading.Thread(target=accept, daemon=True).start()
sys.exit(subprocess.run(["./echocheck", "verify", "tcp", "127.0.0.1",
                         str(server.getsockname()[1])]).returncode)
EOF
    python3 alter.py echo; echo "faithful: $?"
    python3 alter.py alter; echo "altered: $?"
}
export ROOT

auto_tests() {
if [ -z "${BZIMAGE:-}" ]; then
    skip_case "virtio-fault-inject" "no guest kernel, build one with tools/build_guest_kernel.sh"
    return
fi
KDIR="$(cd "$(dirname "$BZIMAGE")/../../.." && pwd)"
rm -rf -- "$W"
mkdir -p "$W"

head1 "the data checks notice wrong data"
run_case "blkcheck: another block's content, and a half-written block, are wrong data" \
    bash -c "$(declare -f check_blkcheck); check_blkcheck $W"
expect_rc 0
expect_line "intact: 0"
expect_re "holds block [0-9]+ write [0-9]+, expected"
expect_line "swapped: 1"
expect_has "(mixed)"
expect_line "torn: 1"
end_case

run_case "echocheck: one changed byte is wrong data" \
    bash -c "$(declare -f check_echocheck); check_echocheck $W"
expect_rc 0
expect_line "faithful: 0"
expect_re "got [0-9a-f]+ at offset [0-9]+, sent"
expect_line "altered: 1"
end_case

local kind variant
declare -A CELLS=(
    [blk]="none.all.s1 rebind.all.s1 cpus.all.s1 transport_rebind.reorder.s1 suspend.all.s1 point.rebind.release.90"
    [scsi]="none.all.s1 rebind.batch.s1 replug.all.s1 hibernate.reorder.s1"
    [pmem]="none.all.s1 rebind.all.s1 suspend.irq.s1"
    [net]="none.all.s1 rebind.all.s1 channels.all.s1 updown.batch.s1 settings.all.s1 suspend.slow.s1"
    [console]="none.all.s1 rebind.all.s1 hibernate.irq.s1 port_replug.all.s1 point.suspend.irq.60"
    [vsock]="none.all.s1 rebind.all.s1 suspend.batch.s1"
    [rng]="none.all.s1 rebind.all.s1 suspend.slow.s1 point.rebind.config.20"
    [fs]="none.all.s1 rebind.all.s1 replug.reorder.s1"
    [9p]="none.all.s1 rebind.all.s1 replug.reorder.s1"
    [balloon]="none.all.s1 rebind.all.s1 suspend.irq.s1"
    [mem]="none.all.s1 none.irq.s1"
    [kv]="none.all.s1 rebind.all.s1 suspend.batch.s1 transport_rebind.reorder.s1 replug.all.s1"
    [iommu]="none.all.s1 none.batch.s1 cpus.reorder.s1"
    [blk-mmio]="none.all.s1 transport_rebind.all.s1 suspend.reorder.s1"
    [blk-packed]="none.all.s1 rebind.reorder.s1 suspend.all.s1"
)
local kinds=(blk scsi pmem net console vsock rng fs 9p balloon mem kv iommu blk-mmio blk-packed)
unshare -rn true 2>/dev/null || kinds=("${kinds[@]/net}")

# 起 guest 的时间占了大头，几个一起跑
for kind in "${kinds[@]}"; do
    [ -n "$kind" ] || continue
    while [ "$(jobs -rp | wc -l)" -ge "$JOBS" ]; do wait -n; done
    variant=()
    case $kind in
    *-mmio) variant=(--transport mmio) ;;
    *-packed) variant=(--packed) ;;
    esac
    # shellcheck disable=SC2046,SC2086
    run_tool "$kind" "${kind%-*}" "${variant[@]}" $(only ${CELLS[$kind]}) &
done
while [ "$(jobs -rp | wc -l)" -ge "$JOBS" ]; do wait -n; done
run_tool wrong blk --cells wrong &
wait

head1 "legal faults, ordinary operations: nothing breaks"
for kind in "${kinds[@]}"; do
    [ -n "$kind" ] || { skip_case "net" "unprivileged user namespaces are not available"; continue; }
    run_case "$kind: ${CELLS[$kind]}" bash -c 'show "$1"' - "$W/$kind"
    expect_rc 0
    expect_has "$(wc -w <<< "${CELLS[$kind]}") cells, 0 failed"
    end_case
done

head1 "the faults were really there"
run_case "blk: completions held and handed over out of order, extra notifications" \
    grep -h "q[0-9]: completions" "$W"/blk/boot1/monitor.log
expect_re 'delayed [1-9][0-9]* reordered [1-9]'
expect_re 'delayed [0-9]+ merged [0-9]+ extra [1-9]'
expect_re 'config changes [1-9]'
end_case

run_case "blk: the point cell reached its register access" grep -h " at 90 " "$W"/blk/boot1/monitor.log
expect_has "at 90 reached"
end_case

run_case "net: filter and queue changes went through a delayed control queue" \
    grep -h "q8: completions" "$W"/net/boot1/monitor.log
expect_re 'completions [1-9]'
end_case

head1 "what is broken is noticed"
run_case "blk: a request that never completes hangs the load; the next cell runs in a new guest" \
    bash -c 'show "$1"' - "$W/wrong"
expect_rc 1
expect_has "wrong.id                 not ok none: stopping the load did not finish"
expect_has "wrong.repeat             not ok none"
expect_has "3 cells, 2 failed, 2 boots"
end_case

run_case "blk: the driver says what it saw in the used ring" \
    grep -hE "out of range|is not a head" "$W"/wrong/boot1/console.log "$W"/wrong/boot2/console.log
expect_re 'id [0-9]+ out of range'
expect_re 'id [0-9]+ is not a head'
end_case
}

manual_guide() {
guide "every operation and every register access, on a kernel with KASAN and lockdep" \
    "tools/virtio_fault/virtio_fault.py blk" "0 failed; needs guest-kernel-debug/, see --help"
}

suite_main "$@"
