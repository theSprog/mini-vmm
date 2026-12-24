#!/usr/bin/env bash
# 创建 vhost-vdpa 测试用的两台模拟设备（vdpa_sim 的网卡和磁盘），让调用者
# 不用 root 就能打开它们。设备在重启后消失，每次开机后跑一次。
#
# vhost_vdpa 和 virtio_vdpa 都能绑定 vDPA 设备；后者会把设备交给宿主自己的
# virtio 驱动，VMM 就拿不到了。所以创建期间关掉总线的自动绑定，用
# driver_override 指定 vhost_vdpa。
set -euo pipefail

readonly EXIT_OK=0
readonly EXIT_FAIL=1
readonly EXIT_USAGE=2

readonly NET_DEV=vdpa-net0
readonly BLK_DEV=vdpa-blk0
# vdpasim_net 不指定时 MAC 全 0，guest 的网卡因此起不来
readonly NET_MAC=52:54:00:12:34:57
readonly BUS=/sys/bus/vdpa
readonly GROUP=kvm
readonly UNIT=minivmm-vdpa.service
readonly UNIT_FILE=/etc/systemd/system/$UNIT
# 服务以 root 运行，所以执行一份 root 所有的副本：直接执行仓库里的脚本，等于让
# 能写仓库的任何进程在下次开机时拿到 root
readonly BOOT_SCRIPT=/usr/local/sbin/minivmm-setup-vdpa

usage() {
    cat <<EOF
Usage: sudo $0 [--remove | --install | --uninstall]

Create the vDPA simulator devices used by the vhost-vdpa tests and make
them usable without root:
  $NET_DEV  vdpasim_net with MAC $NET_MAC, bound to vhost_vdpa
  $BLK_DEV  vdpasim_blk, bound to vhost_vdpa

Options:
  --remove    delete both devices (group membership stays)
  --install   create the devices now and at every boot, through the systemd
              service $UNIT
  --uninstall stop creating them at boot; existing devices stay
  -h, --help  show this help

EXAMPLE
  $ sudo tools/setup_vdpa.sh            # until the next reboot
  $ sudo tools/setup_vdpa.sh --install  # now and at every boot
  $ ls -l /dev/vhost-vdpa-*             # group $GROUP, mode 0660
  $ sudo tools/setup_vdpa.sh --remove

NOTE
  * Gives the device nodes to group $GROUP, mode 0660, and adds the invoking
    user (\$SUDO_USER) to that group. The group takes effect at the next
    login; until then an ACL on the nodes grants access.
  * --install copies this script to $BOOT_SCRIPT, owned by root,
    and the service runs the copy. Run --install again after changing it.
  * Devices vanish on reboot. Running again keeps existing devices, except
    that vdpa-net0 is recreated when its MAC differs (the MAC can only be
    set when the device is added).
  * Needs CONFIG_VDPA_SIM_NET, CONFIG_VDPA_SIM_BLOCK and CONFIG_VHOST_VDPA,
    and the iproute2 'vdpa' tool.
EOF
}

die() {
    echo "error: $*" >&2
    exit "$EXIT_FAIL"
}

# 设备 $1 的 /dev 节点，没有绑到 vhost_vdpa 时输出空
dev_node() {
    local d
    for d in "$BUS/devices/$1"/vhost-vdpa-*; do
        [[ -e $d ]] && echo "/dev/${d##*/}"
    done
    return 0
}

# vdpa_dev_mac NAME：设备配置里的 MAC
vdpa_dev_mac() {
    vdpa dev config show "$1" | sed -n 's/.* mac \([0-9a-f:]*\) .*/\1/p'
}

# create NAME MGMTDEV [vdpa dev add 的其余参数]
create() {
    local name=$1 mgmt=$2 node
    shift 2
    if [[ ! -e $BUS/devices/$name ]]; then
        echo 0 >"$BUS/drivers_autoprobe"
        # 失败时也要恢复自动绑定，不然之后别的 vDPA 设备都不会被绑定
        if ! vdpa dev add name "$name" mgmtdev "$mgmt" "$@"; then
            echo 1 >"$BUS/drivers_autoprobe"
            die "cannot create $name on $mgmt"
        fi
        echo vhost_vdpa >"$BUS/devices/$name/driver_override"
        echo "$name" >"$BUS/drivers_probe"
        echo 1 >"$BUS/drivers_autoprobe"
    fi
    node=$(dev_node "$name")
    [[ -n $node ]] || die "$name exists but is not bound to vhost_vdpa (unbind it, or --remove and retry)"
    # 不用 udev 规则：vhost_vdpa 的设备既没有 class 也没有 bus，内核不为它发
    # uevent（drivers/base/core.c 的 dev_uevent_filter），规则不会被执行。节点由
    # devtmpfs 在绑定时同步建好
    chgrp "$GROUP" "$node"
    chmod 0660 "$node"
    [[ -n ${SUDO_USER:-} ]] && setfacl -m "u:$SUDO_USER:rw" "$node"
    echo "$name -> $node"
}

remove() {
    local name
    for name in "$NET_DEV" "$BLK_DEV"; do
        if [[ -e $BUS/devices/$name ]]; then
            vdpa dev del "$name"
            echo "removed $name"
        fi
    done
}

install_boot() {
    [[ -d /run/systemd/system ]] || die "--install needs systemd as the init system"
    install -D -o root -g root -m 0755 "$0" "$BOOT_SCRIPT"
    cat >"$UNIT_FILE" <<EOF
[Unit]
Description=Create the vDPA simulator devices for the mini-vmm tests
After=systemd-modules-load.service

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=$BOOT_SCRIPT

[Install]
WantedBy=multi-user.target
EOF
    systemctl daemon-reload
    systemctl enable "$UNIT"
    # 用服务自己跑一遍，开机时会遇到的问题现在就能看到
    systemctl restart "$UNIT" || die "$UNIT failed: journalctl -u $UNIT"
    echo "installed $UNIT_FILE and $BOOT_SCRIPT"
}

uninstall_boot() {
    if [[ -e $UNIT_FILE ]]; then
        systemctl disable "$UNIT"
        rm -f "$UNIT_FILE"
        systemctl daemon-reload
    fi
    rm -f "$BOOT_SCRIPT"
    echo "removed $UNIT_FILE and $BOOT_SCRIPT"
}

main() {
    local mode=create
    case "${1:-}" in
        -h|--help) usage; exit "$EXIT_OK" ;;
        --remove) mode=remove ;;
        --install) mode=install ;;
        --uninstall) mode=uninstall ;;
        "") ;;
        *) echo "unknown argument: $1 (see --help)" >&2; exit "$EXIT_USAGE" ;;
    esac
    [[ $# -le 1 ]] || { echo "too many arguments (see --help)" >&2; exit "$EXIT_USAGE"; }
    [[ $EUID -eq 0 ]] || die "needs root: sudo $0 ${1:-}"
    if [[ $mode == uninstall ]]; then
        uninstall_boot
        exit "$EXIT_OK"
    fi
    command -v vdpa >/dev/null || die "the iproute2 'vdpa' tool is missing"
    [[ -d $BUS ]] || die "no vDPA bus: the kernel lacks CONFIG_VDPA"

    if [[ $mode == remove ]]; then
        remove
        exit "$EXIT_OK"
    fi

    if [[ -n ${SUDO_USER:-} ]] && ! grep -qwx "$GROUP" <<<"$(id -nG "$SUDO_USER" | tr ' ' '\n')"; then
        usermod -aG "$GROUP" "$SUDO_USER"
        echo "added $SUDO_USER to group $GROUP (effective at the next login)"
    fi
    # MAC 只能在创建时指定，已有的设备 MAC 不对就重建
    if [[ -e $BUS/devices/$NET_DEV && $(vdpa_dev_mac "$NET_DEV") != "$NET_MAC" ]]; then
        vdpa dev del "$NET_DEV"
        echo "recreating $NET_DEV to set its MAC"
    fi
    create "$NET_DEV" vdpasim_net mac "$NET_MAC"
    create "$BLK_DEV" vdpasim_blk
    if [[ $mode == install ]]; then
        install_boot
    fi
}

main "$@"
