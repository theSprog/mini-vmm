# tests/mutants/legacy-devices.py — 传统设备（目前是串口的输入反压）的源码
# 变异体，由 tests/mutate.py 读取
#
# 串口接收 FIFO 的契约由 serial8250_test 挡住（tests=），默认的 negctl 会跑。
# COM1 和 chardev 之间的接线只有真实的 VMM 程序看得出来，是 e2e mutant
# （suite=），要跑它们：
#   tests/mutate.py legacy-devices

DEV = "src/devices/platform/serial8250.c"
MACHINE = "src/machine.c"

MUTANTS = [
    dict(
        name="rx-accepts-all",
        breaks="input the FIFO cannot hold stays with the sender instead of being dropped",
        file=MACHINE,
        old="    return serial8250_receive(opaque, buf, len);\n",
        new="    serial8250_receive(opaque, buf, len);\n    return len;\n",
        suite="legacy-devices",
        case="比串口 FIFO 长得多的命令完整到达 shell",
    ),
    dict(
        name="rx-space-not-wired",
        breaks="the sender is told when the guest makes room, else input stalls",
        file=MACHINE,
        old="        m->com1.rx_space = com1_rx_space;\n",
        new="",
        suite="legacy-devices",
        case="比串口 FIFO 长得多的命令完整到达 shell",
    ),
    dict(
        name="rbr-read-no-notify",
        breaks="every RBR read that frees a slot notifies the sender",
        file=DEV,
        old="            s->rx_tail = (s->rx_tail + 1) % SERIAL_RX_BUF;\n            rx_notify(s);\n",
        new="            s->rx_tail = (s->rx_tail + 1) % SERIAL_RX_BUF;\n",
        tests=["serial8250_test"],
    ),
    dict(
        name="fcr-clear-no-notify",
        breaks="clearing the receive FIFO notifies the sender",
        file=DEV,
        old="            s->rx_head = s->rx_tail = 0;\n            rx_notify(s);\n",
        new="            s->rx_head = s->rx_tail = 0;\n",
        tests=["serial8250_test"],
    ),
    dict(
        name="loop-takes-input",
        breaks="16550 loopback disconnects the external input",
        file=DEV,
        old="    while (n < len && !(s->mcr & UART_MCR_LOOP)) {\n",
        new="    while (n < len) {\n",
        tests=["serial8250_test"],
    ),
    dict(
        name="loop-exit-no-notify",
        breaks="leaving loopback reconnects the input and notifies the sender",
        file=DEV,
        old="        if ((s->mcr & UART_MCR_LOOP) && !(v & UART_MCR_LOOP))\n            rx_notify(s);\n",
        new="",
        tests=["serial8250_test"],
    ),
    dict(
        name="reset-no-notify",
        breaks="machine reset empties the FIFO and notifies the sender",
        file=DEV,
        old="    update_irq(s);\n    rx_notify(s);\n    lock_release(&s->lock);\n}\n",
        new="    update_irq(s);\n    lock_release(&s->lock);\n}\n",
        tests=["serial8250_test"],
    ),
    dict(
        name="fifo-overrun",
        breaks="a full FIFO refuses input rather than overwriting unread bytes",
        file=DEV,
        old="        if (next == s->rx_tail)\n            break;\n",
        new="",
        tests=["serial8250_test"],
    ),
]
