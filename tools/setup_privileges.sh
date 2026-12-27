#!/usr/bin/env bash
# 让测试不用 root 就能做三件内核只许特权进程做的事：装载 TAP 分流用的 eBPF 程序，装载 AF_XDP 用的
# XDP 程序，把用户态的 VDUSE 设备接到 vDPA 总线上。只要运行一次，重启之后仍然有效。
#
# 装进系统的都是 root 所有的副本：直接用仓库里的文件，等于让能写仓库的任何进程拿到 root。
set -euo pipefail

readonly GROUP=kvm
readonly BPF=/usr/local/libexec/minivmm-bpf
readonly XDP=/usr/local/libexec/minivmm-xdp-load
readonly XDP_BUILD=$(dirname "$(realpath "${BASH_SOURCE[0]}")")/../build/xdp-load
readonly VDUSE=/usr/local/sbin/minivmm-vduse
readonly RULE=/etc/udev/rules.d/70-minivmm-vduse.rules
readonly SUDOERS=/etc/sudoers.d/minivmm-vduse

usage() {
    cat <<END
Usage: sudo $0 [--remove]

Let the invoking user (\$SUDO_USER) run the virtio-net-rss, af-xdp and vduse tests
without root. Run make first, then this once; it lasts across reboots.

Installs:
  $BPF
        a copy of setpriv with CAP_BPF, for group $GROUP only. It starts a command
        that may load eBPF programs but has no other privilege:
        $BPF --inh-caps +bpf --ambient-caps +bpf COMMAND
  $XDP
        a copy of build/xdp-load with CAP_BPF and CAP_NET_ADMIN, for group $GROUP
        only. It loads the one XDP program built into it and hands it to a command
        that gets no privilege. A process that has the program can put it on an
        interface of its own network namespace, where it changes nothing until
        somebody with CAP_NET_RAW opens an AF_XDP socket for it
  $RULE
        gives /dev/vduse/* to group $GROUP
  $VDUSE and $SUDOERS
        the user may run this one script as root without a password. It only
        attaches and detaches vDPA devices named minivmm-*, see its --help

Options:
  --remove    delete all of the above
  -h, --help  show this help

EXAMPLE
  $ sudo tools/setup_privileges.sh
END
}

die() { echo "error: $*" >&2; exit 1; }

write_vduse_helper() {
    cat <<'END'
#!/bin/bash -p
# minivmm-vduse — 把一个 VDUSE 设备接到 vDPA 总线上，或者取下来。由 mini-vmm 的
# tools/setup_privileges.sh 安装，普通用户经 sudo 运行，所以参数一律先核对
set -euo pipefail
export PATH=/usr/sbin:/usr/bin

readonly BUS=/sys/bus/vdpa
usage() {
    echo "Usage: sudo minivmm-vduse attach NAME virtio|vhost"
    echo "       sudo minivmm-vduse detach NAME"
    echo
    echo "NAME is minivmm- followed by up to 16 of a-z, 0-9 and -. The VDUSE device must"
    echo "already exist and be served. attach prints the resulting device node: a host"
    echo "disk for virtio, /dev/vhost-vdpa-N for vhost; group kvm may read and write it."
}
die() { echo "minivmm-vduse: $*" >&2; exit 1; }

case "${1:-}" in -h|--help) usage; exit 0 ;; esac
[[ ${2:-} =~ ^minivmm-[a-z0-9-]{1,16}$ ]] || { usage >&2; exit 2; }
name=$2
dev=$BUS/devices/$name

if [[ $1 == detach && $# == 2 ]]; then
    exec vdpa dev del "$name"
fi
[[ $1 == attach && $# == 3 ]] || { usage >&2; exit 2; }
case $3 in
    virtio) driver=virtio_vdpa ;;
    vhost)  driver=vhost_vdpa ;;
    *) usage >&2; exit 2 ;;
esac

# 两个驱动都能认领新设备，所以创建期间关掉自动绑定，用 driver_override 指定一个
exec 9>/run/minivmm-vduse.lock
flock 9
trap 'echo 1 > $BUS/drivers_autoprobe' EXIT
echo 0 > $BUS/drivers_autoprobe
vdpa dev add name "$name" mgmtdev vduse
echo $driver > "$dev/driver_override"
echo "$name" > $BUS/drivers_probe
[[ -e $dev/driver ]] || { vdpa dev del "$name"; die "$driver did not accept $name"; }

# udev 会按自己的规则再设一次磁盘节点的权限，等它做完
udevadm settle --timeout=10 || true
nodes=0
for path in "$dev"/virtio*/block/* "$dev"/vhost-vdpa-*; do
    [[ -e $path ]] || continue
    node=/dev/${path##*/}
    chgrp kvm "$node"
    chmod 0660 "$node"
    echo "$node"
    nodes=$((nodes + 1))
done
[[ $nodes -gt 0 ]] || { vdpa dev del "$name"; die "$name has no device node"; }
END
}

remove() {
    rm -f "$BPF" "$XDP" "$VDUSE" "$RULE" "$SUDOERS"
    udevadm control --reload
    if [[ -e /dev/vduse/control ]]; then
        chown root:root /dev/vduse/control
        chmod 0600 /dev/vduse/control
    fi
    echo "removed"
}

install_all() {
    local tmp
    tmp=$(mktemp -d)
    # shellcheck disable=SC2064
    trap "rm -rf '$tmp'" EXIT

    install -D -o root -g "$GROUP" -m 0750 "$(command -v setpriv)" "$BPF"
    setcap cap_bpf=ep "$BPF"
    install -D -o root -g "$GROUP" -m 0750 "$XDP_BUILD" "$XDP"
    setcap cap_bpf,cap_net_admin=ep "$XDP"

    write_vduse_helper > "$tmp/helper"
    install -D -o root -g root -m 0755 "$tmp/helper" "$VDUSE"
    # 语法错误的 sudoers 会让 sudo 整个不能用，所以先检查再放进去
    echo "$SUDO_USER ALL=(root) NOPASSWD: $VDUSE" > "$tmp/sudoers"
    visudo -c -q -f "$tmp/sudoers" || die "the sudoers line is not valid"
    install -o root -g root -m 0440 "$tmp/sudoers" "$SUDOERS"

    echo "SUBSYSTEM==\"vduse\", GROUP=\"$GROUP\", MODE=\"0660\"" > "$tmp/rule"
    install -D -o root -g root -m 0644 "$tmp/rule" "$RULE"
    udevadm control --reload
    udevadm trigger --settle --action=change --subsystem-match=vduse
}

as_user() { runuser -u "$SUDO_USER" -- "$@"; }

check() {
    local bad=0
    # CAP_BPF 是第 39 位
    if as_user "$BPF" --inh-caps +bpf --ambient-caps +bpf grep -q '^CapEff:.*0000008000000000$' \
        /proc/self/status; then
        echo "ok   $SUDO_USER can start a command with CAP_BPF"
    else
        echo "FAIL $BPF does not give CAP_BPF"; bad=1
    fi
    if as_user "$XDP" prog grep -q '^CapEff:.*0000000000000000$' /proc/self/status; then
        echo "ok   $SUDO_USER can start a command with the XDP program and no privilege"
    else
        echo "FAIL $XDP does not load the program"; bad=1
    fi
    if as_user test -r /dev/vduse/control -a -w /dev/vduse/control; then
        echo "ok   $SUDO_USER can open /dev/vduse/control"
    else
        echo "FAIL /dev/vduse/control: $(ls -l /dev/vduse/control 2>&1)"; bad=1
    fi
    if as_user sudo -n "$VDUSE" --help > /dev/null; then
        echo "ok   $SUDO_USER can run $VDUSE through sudo"
    else
        echo "FAIL sudo -n $VDUSE"; bad=1
    fi
    return $bad
}

case "${1:-}" in
    -h|--help) usage; exit 0 ;;
    ""|--remove) ;;
    *) echo "unknown argument: $1 (see --help)" >&2; exit 2 ;;
esac
[[ $EUID -eq 0 ]] || die "needs root: sudo $0"
if [[ ${1:-} == --remove ]]; then
    remove
    exit 0
fi
[[ -n ${SUDO_USER:-} && $SUDO_USER != root ]] || die "run it with sudo as the user who runs the tests"
members=$(getent group "$GROUP" | cut -d: -f4)
[[ ",$members," == *",$SUDO_USER,"* ]] ||
    die "$SUDO_USER is not in group $GROUP"
[[ -x $XDP_BUILD ]] || die "$XDP_BUILD is missing, run make first"
install_all
check
