# tests/mutants/virtio-console.py — 里程碑 virtio-console 的源码变异体，由
# tests/mutate.py 读取
#
# 判据是 VirtIO 1.4 第 5.3 节（队列编号、max_nr_ports、控制消息的格式和
# 握手顺序、RESIZE 跟着 {cols, rows}、PORT_NAME 不带 NUL、没有 MULTIPORT 时
# 大小走配置空间），Linux drivers/char/virtio_console.c 的行为（guest 侧没
# 打开的端口收到的数据直接丢掉、控制 buffer 按长度解析），以及
# include/chardev/chardev.h 的契约（前端少收即暂停、对端断开在暂存交完之后
# 才报 CLOSED）。单元 mutant 由 virtio_serial_test 和 chardev_test 挡住。
#
# 终端大小取自真终端、端口热删要真实 guest 才看得出来，是 e2e mutant
# （suite=），只在点名运行或带 --e2e 时跑：
#   tests/mutate.py virtio-console

SER = "src/virtio/serial.c"
CHR = "src/chardev/chardev.c"
SOCK = "src/chardev/socket.c"
LISTEN = "src/unix_listen.c"
STDIO = "src/chardev/stdio.c"
T = ["virtio_serial_test"]
TC = ["chardev_test"]

MUTANTS = [
    dict(
        name="port-rxq-overlaps-control",
        breaks="VirtIO 5.3.2: port 1 uses queues 4 and 5, queues 2 and 3 are the control queues",
        file=SER,
        old="static unsigned rxq(unsigned nr) { return nr ? 2 * nr + 2 : 0; }",
        new="static unsigned rxq(unsigned nr) { return nr ? 2 * nr : 0; }",
        tests=T,
    ),
    dict(
        name="queue-count-short",
        breaks="VirtIO 5.3.2: with MULTIPORT there are (max_nr_ports + 1) * 2 queues",
        file=SER,
        old="multiport ? (max_ports + 1) * 2 : 2;",
        new="multiport ? max_ports * 2 : 2;",
        tests=T,
    ),
    dict(
        name="max-nr-ports-off-by-one",
        breaks="VirtIO 5.3.4: max_nr_ports is the number of ports the device can have",
        file=SER,
        old="s->config.max_nr_ports = htole32(s->max_ports);",
        new="s->config.max_nr_ports = htole32(s->max_ports + 1);",
        tests=T,
    ),
    dict(
        name="multiport-always-offered",
        breaks="multiport=off must not offer VIRTIO_CONSOLE_F_MULTIPORT",
        file=SER,
        old="    if (multiport)\n        s->vd.dev_features |= 1ULL << VIRTIO_CONSOLE_F_MULTIPORT;",
        new="    s->vd.dev_features |= 1ULL << VIRTIO_CONSOLE_F_MULTIPORT;",
        tests=T,
    ),
    dict(
        name="resize-rows-first",
        breaks="VirtIO 5.3.6.2: RESIZE is followed by struct { le16 cols; le16 rows; }",
        file=SER,
        old="uint16_t size[2] = { htole16(p->cols), htole16(p->rows) };",
        new="uint16_t size[2] = { htole16(p->rows), htole16(p->cols) };",
        tests=T,
    ),
    dict(
        name="name-with-nul",
        breaks="VirtIO 5.3.6.2: PORT_NAME carries the name without a terminating NUL",
        file=SER,
        old="        n += strlen(p->name);",
        new="        n += strlen(p->name) + 1;",
        tests=T,
    ),
    dict(
        name="no-coalescing",
        breaks="repeated OPEN messages for a port collapse into one carrying the latest value",
        file=SER,
        old="        if (m->id == id && m->event == event) {",
        new="        if (false && m->id == id && m->event == event) {",
        tests=T,
    ),
    dict(
        name="purge-keeps-queued",
        breaks="messages queued for a removed port must not reach the driver",
        file=SER,
        old="        if (m.id != id || m.event == VIRTIO_CONSOLE_PORT_REMOVE)",
        new="        if (true)",
        tests=T,
    ),
    dict(
        name="remove-without-add",
        breaks="VirtIO 5.3.6.2: the device MUST NOT remove a port it has not added",
        file=SER,
        old="    if (add_sent)\n        ctrl_queue(s, id, VIRTIO_CONSOLE_PORT_REMOVE, 1);",
        new="    (void)add_sent;\n    ctrl_queue(s, id, VIRTIO_CONSOLE_PORT_REMOVE, 1);",
        tests=T,
    ),
    dict(
        name="short-ctrl-buffer-consumed",
        breaks="a control buffer too short for a message is returned to the ring unused, "
               "the driver would parse a truncated message",
        file=SER,
        old="            vq_rewind(q, &e.ref);\n        s->fifo_head",
        new="            vq_push(q, &e, 0);\n        s->fifo_head",
        tests=T,
    ),
    dict(
        name="kept-port-forgotten",
        breaks="PORT_READY without DEVICE_READY means the driver knows the port",
        file=SER,
        old="        s->driver_ready = p->add_sent = true;\n",
        new="",
        tests=T,
    ),
    dict(
        name="device-ready-adds-nothing",
        breaks="VirtIO 5.3.6.2: after DEVICE_READY the device sends PORT_ADD for every port",
        file=SER,
        old="                ctrl_queue(s, i, VIRTIO_CONSOLE_PORT_ADD, 1);",
        new="                ;",
        tests=T,
    ),
    dict(
        name="console-port-not-announced",
        breaks="VirtIO 5.3.6.2: a console port is announced with CONSOLE_PORT after PORT_READY",
        file=SER,
        old="        ctrl_queue(s, p->nr, VIRTIO_CONSOLE_CONSOLE_PORT, 1);",
        new="        ;",
        tests=T,
    ),
    dict(
        name="host-open-not-announced",
        breaks="a port whose host side is already connected reports PORT_OPEN 1 once ready",
        file=SER,
        old="    if (p->host_open)\n        ctrl_queue(s, p->nr, VIRTIO_CONSOLE_PORT_OPEN, 1);",
        new="    if (false)\n        ctrl_queue(s, p->nr, VIRTIO_CONSOLE_PORT_OPEN, 1);",
        tests=T,
    ),
    dict(
        name="host-close-reported-open",
        breaks="a host disconnect is reported as PORT_OPEN 0",
        file=SER,
        old="            ctrl_queue(s, p->nr, VIRTIO_CONSOLE_PORT_OPEN, p->host_open);",
        new="            ctrl_queue(s, p->nr, VIRTIO_CONSOLE_PORT_OPEN, 1);",
        tests=T,
    ),
    dict(
        name="input-ignores-guest-open",
        breaks="Linux in_intr drops data for a port the guest has not opened, "
               "so input waits until PORT_OPEN 1",
        file=SER,
        old="return p->ready && p->guest_open && virtio_queue_live",
        new="return p->ready && virtio_queue_live",
        tests=T,
    ),
    dict(
        name="guest-open-no-resume",
        breaks="input paused while the guest port was closed restarts when the guest opens it",
        file=SER,
        old="        if (p->guest_open && p->chr)\n            chardev_resume(p->chr);",
        new="        if (false && p->guest_open && p->chr)\n            chardev_resume(p->chr);",
        tests=T,
    ),
    dict(
        name="nonmultiport-port0-closed",
        breaks="without MULTIPORT there is no PORT_OPEN, port 0 is open as soon as the driver is",
        file=SER,
        old="    p->ready = true;\n    p->guest_open = true;",
        new="    p->ready = true;\n    p->guest_open = false;",
        tests=T,
    ),
    dict(
        name="tx-partial-restarts",
        breaks="a chain the chardev took only partly continues from where it stopped",
        file=SER,
        old="n = vq_seg_slice(iov, e->seg, e->n_out, p->tx_off, total - p->tx_off);",
        new="n = vq_seg_slice(iov, e->seg, e->n_out, 0, total);",
        tests=T,
    ),
    dict(
        name="tx-partial-completed",
        breaks="a chain the chardev took only partly stays in the ring until it is all written",
        file=SER,
        old="                vq_rewind(q, &e.ref);\n                p->tx_wait = true;",
        new="                vq_push(q, &e, 0);\n                p->tx_wait = true;",
        tests=T,
    ),
    dict(
        name="console-tx-waits",
        breaks="console output the chardev cannot take is dropped, the hvc driver spins until "
               "the buffer is used",
        file=SER,
        old="            if (!p->console)\n                return false;",
        new="            return false;",
        tests=T,
    ),
    dict(
        name="serial-tx-dropped",
        breaks="a port that is not a console waits for a full chardev and loses nothing",
        file=SER,
        old="            if (!p->console)\n                return false;",
        new="",
        tests=T,
    ),
    dict(
        name="tx-no-peer-counted-as-sent",
        breaks="output discarded for want of a peer is reported as dropped, not as sent",
        file=SER,
        old="chardev_connected(p->chr) ? &p->tx_bytes : &p->tx_dropped;",
        new="&p->tx_bytes;",
        tests=T,
    ),
    dict(
        name="console-tx-drop-uncounted",
        breaks="dropped console output shows up in the port's statistics",
        file=SER,
        old="            p->tx_dropped += total - p->tx_off;",
        new="",
        tests=T,
    ),
    dict(
        name="config-irq-with-multiport",
        breaks="with MULTIPORT the driver ignores the config size, the size goes in RESIZE only",
        file=SER,
        old="    if (s->f_size && !s->multiport)\n        virtio_config_changed(&s->vd);",
        new="    if (s->f_size)\n        virtio_config_changed(&s->vd);",
        tests=T,
    ),
    dict(
        name="no-resize-message",
        breaks="with MULTIPORT a terminal resize reaches a ready console port as RESIZE",
        file=SER,
        old="    if (s->multiport && s->f_size && p->ready) {",
        new="    if (false) {",
        tests=T,
    ),
    dict(
        name="reset-keeps-ready",
        breaks="after a reset the driver must see every port announced again",
        file=SER,
        old="p->add_sent = p->ready = p->guest_open = false;",
        new="p->add_sent = p->guest_open = false;",
        tests=T,
    ),
    dict(
        name="deliver-ignores-short-receive",
        breaks="chardev.h: a short receive means the frontend is full, input pauses",
        file=CHR,
        old="        if (n < c->len) {\n            c->len -= n;\n            return false;\n        }\n        c->len = 0;",
        new="        if (n == 0)\n            return false;\n        c->len -= n;",
        tests=TC,
    ),
    dict(
        name="closed-before-drained",
        breaks="chardev.h: CLOSED comes after every byte the peer sent has been delivered",
        file=CHR,
        old="    c->eof = true;\n    chardev_input(c);",
        new="    chardev_event(c, CHARDEV_CLOSED);\n    chardev_input(c);",
        tests=TC,
    ),
    dict(
        name="ctrl-a-x-ignored",
        breaks="Ctrl-A x quits even when no frontend reads the terminal",
        file=STDIO,
        old="        if (b == 'x' || b == 'X')",
        new="        if (false)",
        tests=TC,
    ),
    dict(
        name="stale-socket-kept",
        breaks="a socket file left by an earlier run is replaced, otherwise bind fails",
        file=LISTEN,
        old="    if (unlink(path) != 0) {",
        new="    if (false) {",
        tests=TC,
    ),
    dict(
        name="non-socket-removed",
        breaks="path= naming a regular file is refused, never deleted",
        file=LISTEN,
        old="    if (!S_ISSOCK(st.st_mode)) {",
        new="    if (false) {",
        tests=TC,
    ),
    dict(
        name="no-writable-callback",
        breaks="after a short send the frontend is told when the socket can take more",
        file=SOCK,
        old="        s->want_out = true;",
        new="        s->want_out = false;",
        tests=TC,
    ),
    dict(
        name="terminal-size-swapped",
        breaks="the guest sees the host terminal's rows and columns, not the other way round",
        file=STDIO,
        old="    *cols = ws.ws_col;\n    *rows = ws.ws_row;",
        new="    *cols = ws.ws_row;\n    *rows = ws.ws_col;",
        suite="virtio-console",
        case="host 终端改尺寸",
    ),
    dict(
        name="sigwinch-not-forwarded",
        breaks="a host terminal resize reaches the guest",
        file=STDIO,
        old="    chardev_event(c, CHARDEV_RESIZED);",
        new="    (void)c;",
        suite="virtio-console",
        case="host 终端改尺寸",
    ),
    dict(
        name="device-del-keeps-port",
        breaks="device_del removes the port from the guest",
        file="src/devices/hotplug.c",
        old="    d->type->unplug(d);\n    d->dev = NULL;",
        new="    d->dev = NULL;",
        suite="virtio-console",
        case="monitor 运行时加删端口",
    ),
]
