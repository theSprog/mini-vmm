# tests/mutants/isa-serial.py — 第二个串口（--device isa-serial）和 16550 发送一侧的流控的源码变异体，
# 由 tests/mutate.py 读取

DEV = "src/devices/platform/isa_serial.c"
UART = "src/devices/platform/serial8250.c"


def m(name, breaks, file, old, new, *tests):
    return dict(name=name, breaks=breaks, file=file, old=old, new=new, tests=list(tests))


MUTANTS = [
    m("thre-always-set", "a full buffer clears THRE, so the guest waits", UART,
      "(tx_room(s) ? UART_LSR_THRE : 0)", "UART_LSR_THRE", "serial8250_test", "isa_serial_test"),
    m("no-irq-after-room", "room after a full buffer raises the interrupt the guest waits for", UART,
      "    if (!had_room && tx_room(s))\n        s->thri_pending = true;\n", "    (void)had_room;\n",
      "serial8250_test", "isa_serial_test"),
    m("thri-on-enable", "enabling THRI does not pretend that a full buffer is empty", UART,
      "            if (!(s->ier & UART_IER_THRI) && (v & UART_IER_THRI))\n                s->thri_pending = tx_room(s);",
      "            if (!(s->ier & UART_IER_THRI) && (v & UART_IER_THRI))\n                s->thri_pending = true;",
      "serial8250_test"),
    m("temt-too-early", "TEMT means that every byte has left", UART,
      "(s->tx_len ? 0 : UART_LSR_TEMT)", "UART_LSR_TEMT", "serial8250_test"),
    m("reset-drops-output", "a machine reset keeps what the guest has sent", UART,
      "    s->rx_head = s->rx_tail = 0;\n    s->thri_pending = false;\n",
      "    s->rx_head = s->rx_tail = 0;\n    s->tx_len = 0;\n    s->thri_pending = false;\n", "serial8250_test"),
    m("drop-what-does-not-fit", "bytes the chardev does not take are offered again", DEV,
      "        s->off += chardev_write(s->chr, s->pending + s->off, s->len - s->off);\n",
      "        chardev_write(s->chr, s->pending + s->off, s->len - s->off);\n        s->off = s->len;\n",
      "isa_serial_test"),
    m("writable-ignored", "output goes on when the chardev can take more", DEV,
      ".receive = chr_receive, .writable = chr_writable,", ".receive = chr_receive,", "isa_serial_test"),
    m("rx-space-not-wired", "input goes on when the guest has read", DEV,
      "    s->uart.rx_space   = rx_space;\n", "    (void)rx_space;\n", "isa_serial_test"),
    m("not-in-acpi", "the DSDT describes COM2 when it is there, and only then", "src/boot/acpi.c",
      "    if (devs->com2)\n", "    if (0)\n", "boot_tables_test"),
    m("com2-irq-in-acpi", "the DSDT gives COM2 the interrupt that is wired up", "src/boot/acpi.c",
      "SERIAL_COM2_BASE, SERIAL_COM2_IRQ);", "SERIAL_COM2_BASE, SERIAL_COM1_IRQ);", "boot_tables_test"),
]
