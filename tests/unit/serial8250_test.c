/* tests/unit/serial8250_test.c — 用 Linux 8250 的探测序列判定 UART 型号；
 * 接收 FIFO 对 host 输入的反压，发送缓冲对 guest 输出的反压
 *
 * 判据（oracle）：Linux drivers/tty/serial/8250/8250_port.c 里
 * autoconfig()、autoconfig_16550a()、size_fifo() 的寄存器访问顺序和判定条件，
 * 按原样转写在下面。我们要的结论只有一个：任何内核配置下都认成 16550A。
 *
 * 为什么要在单元测试里回放而不是只靠 e2e：e2e 只能覆盖手头那个 guest 内核
 * 的配置。CONFIG_SERIAL_8250_16550A_VARIANTS=n 时变体探测整段跳过，
 * VMM 在 LCR=0xBF、LCR=0xE0 等组合下的错误语义完全暴露不出来；
 * 换一个打开了这个选项的内核，端口就被认成 ST16650V2。这里两条路径都走。
 *
 * 转写时保留了 Linux 的函数结构和判定常量，改 8250_port.c 对照时按函数名找。
 * 与 Linux 的已知差异：mdelay()/锁/RSA 探测省略，它们不改变寄存器序列的判定。
 */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "vmm.h"
#include "devices/platform/serial8250.h"
#include "harness.h"

/* ------------------------------------------------------------------ */
/* 桩：serial8250.c 引用的外部符号                                      */
/* ------------------------------------------------------------------ */

int vmm_log_level = -1;

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    (void)level; (void)file; (void)line; (void)fmt;
}

static struct vmm_io_dev g_dev;

int vmm_register_pio(struct vmm_vm *vm, const struct vmm_io_dev *dev)
{
    (void)vm;
    g_dev = *dev;
    return VMM_OK;
}

/* ------------------------------------------------------------------ */
/* serial_in / serial_out：经由真实的 PIO 回调访问设备                  */
/* ------------------------------------------------------------------ */

static unsigned serial_in(int off)
{
    uint8_t v = 0;
    g_dev.read(g_dev.opaque, (uint64_t)off, 1, &v);
    return v;
}

static void serial_out(int off, unsigned v)
{
    uint8_t b = (uint8_t)v;
    g_dev.write(g_dev.opaque, (uint64_t)off, 1, &b);
}

/* include/uapi/linux/serial_reg.h 里的常量 */
#define UART_RX   0
#define UART_TX   0
#define UART_IER  1
#define UART_IIR  2
#define UART_FCR  2
#define UART_EFR  2
#define UART_LCR  3
#define UART_MCR  4
#define UART_LSR  5
#define UART_MSR  6
#define UART_DLL  0
#define UART_DLM  1

#define UART_IER_ALL_INTR 0x0f
#define UART_IER_THRI     0x02
#define UART_IER_UUE      0x40
#define UART_FCR_ENABLE_FIFO 0x01
#define UART_FCR_CLEAR_RCVR  0x02
#define UART_FCR_CLEAR_XMIT  0x04
#define UART_FCR7_64BYTE     0x20
#define UART_IIR_NO_INT              0x01
#define UART_IIR_THRI                0x02
#define UART_IIR_FIFO_ENABLED        0xc0
#define UART_IIR_FIFO_ENABLED_8250   0x00
#define UART_IIR_FIFO_ENABLED_16550  0x80
#define UART_IIR_FIFO_ENABLED_16550A 0xc0
#define UART_IIR_64BYTE_FIFO         0x20
#define UART_LCR_CONF_MODE_A 0x80
#define UART_LCR_CONF_MODE_B 0xbf
#define UART_LCR_WLEN8       0x03
#define UART_MCR_RTS  0x02
#define UART_MCR_OUT2 0x08
#define UART_MCR_LOOP 0x10
#define UART_MSR_STATUS_BITS 0xf0
#define UART_MSR_DCD  0x80
#define UART_MSR_CTS  0x10
#define UART_LSR_DR   0x01
#define UART_LSR_THRE 0x20
#define UART_LSR_TEMT 0x40

enum port_type {
    PORT_UNKNOWN, PORT_8250, PORT_16550, PORT_16550A, PORT_16650,
    PORT_16650V2, PORT_16550A_FSL64, PORT_NS16550A, PORT_16750,
    PORT_XSCALE, PORT_U6_16550A,
};

static const char *type_name(enum port_type t)
{
    static const char *n[] = {
        "unknown", "8250", "16550", "16550A", "ST16650", "ST16650V2",
        "16550A_FSL64", "NS16550A", "TI16750", "XScale", "U6_16550A",
    };
    return n[t];
}

/* 探测过程中值得单独断言的中间结果 */
static struct {
    unsigned efr_mode_a;   /* LCR=0x80 下读偏移 2 */
    unsigned efr_mode_b;   /* LCR=0xBF 下读偏移 2 */
    int      fifo_count;   /* size_fifo() 的返回值，-1 表示没执行 */
} g_obs;

static unsigned dl_read(void)
{
    return serial_in(UART_DLL) | (serial_in(UART_DLM) << 8);
}

static void dl_write(unsigned v)
{
    serial_out(UART_DLL, v & 0xff);
    serial_out(UART_DLM, (v >> 8) & 0xff);
}

static int size_fifo(void)
{
    unsigned old_fcr, old_mcr, old_lcr, old_dl;
    int count;

    old_lcr = serial_in(UART_LCR);
    serial_out(UART_LCR, 0);
    old_fcr = serial_in(UART_FCR);
    old_mcr = serial_in(UART_MCR);
    serial_out(UART_FCR, UART_FCR_ENABLE_FIFO |
               UART_FCR_CLEAR_RCVR | UART_FCR_CLEAR_XMIT);
    serial_out(UART_MCR, UART_MCR_LOOP);
    serial_out(UART_LCR, UART_LCR_CONF_MODE_A);
    old_dl = dl_read();
    dl_write(0x0001);
    serial_out(UART_LCR, UART_LCR_WLEN8);
    for (count = 0; count < 256; count++)
        serial_out(UART_TX, (unsigned)count);
    for (count = 0; (serial_in(UART_LSR) & UART_LSR_DR) && count < 256; count++)
        serial_in(UART_RX);
    serial_out(UART_FCR, old_fcr);
    serial_out(UART_MCR, old_mcr);
    serial_out(UART_LCR, UART_LCR_CONF_MODE_A);
    dl_write(old_dl);
    serial_out(UART_LCR, old_lcr);
    return count;
}

static enum port_type autoconfig_16550a(int variants)
{
    enum port_type type = PORT_16550A;
    unsigned status1, status2, iersave;

    if (!variants)
        return type;

    serial_out(UART_LCR, UART_LCR_CONF_MODE_A);
    g_obs.efr_mode_a = serial_in(UART_EFR);
    if (g_obs.efr_mode_a == 0) {
        serial_out(UART_EFR, 0xA8);
        if (serial_in(UART_EFR) != 0) {
            type = PORT_16650;
        } else {
            serial_out(UART_LCR, 0);
            serial_out(UART_FCR, UART_FCR_ENABLE_FIFO | UART_FCR7_64BYTE);
            status1 = serial_in(UART_IIR) &
                      (UART_IIR_64BYTE_FIFO | UART_IIR_FIFO_ENABLED);
            serial_out(UART_FCR, 0);
            serial_out(UART_LCR, 0);
            if (status1 == (UART_IIR_64BYTE_FIFO | UART_IIR_FIFO_ENABLED))
                type = PORT_16550A_FSL64;
        }
        serial_out(UART_EFR, 0);
        return type;
    }

    serial_out(UART_LCR, UART_LCR_CONF_MODE_B);
    g_obs.efr_mode_b = serial_in(UART_EFR);
    if (g_obs.efr_mode_b == 0)
        return PORT_16650V2;        /* autoconfig_has_efr()，没有芯片 ID 时的结论 */

    /* National Semiconductor SuperIO：bank 2 的 EXCR1 能反映 MCR.LOOP */
    serial_out(UART_LCR, 0);
    status1 = serial_in(UART_MCR);
    serial_out(UART_LCR, 0xE0);
    status2 = serial_in(0x02);
    if (!((status2 ^ status1) & UART_MCR_LOOP)) {
        serial_out(UART_LCR, 0);
        serial_out(UART_MCR, status1 ^ UART_MCR_LOOP);
        serial_out(UART_LCR, 0xE0);
        status2 = serial_in(0x02);
        serial_out(UART_LCR, 0);
        serial_out(UART_MCR, status1);
        if ((status2 ^ status1) & UART_MCR_LOOP)
            return PORT_NS16550A;
    }

    /* TI16750：只有 DLAB=1 时 64 字节 FIFO 位才会出现在 IIR bit5 */
    serial_out(UART_LCR, 0);
    serial_out(UART_FCR, UART_FCR_ENABLE_FIFO | UART_FCR7_64BYTE);
    status1 = serial_in(UART_IIR) & (UART_IIR_64BYTE_FIFO | UART_IIR_FIFO_ENABLED);
    serial_out(UART_FCR, UART_FCR_ENABLE_FIFO);
    serial_out(UART_LCR, UART_LCR_CONF_MODE_A);
    serial_out(UART_FCR, UART_FCR_ENABLE_FIFO | UART_FCR7_64BYTE);
    status2 = serial_in(UART_IIR) & (UART_IIR_64BYTE_FIFO | UART_IIR_FIFO_ENABLED);
    serial_out(UART_FCR, UART_FCR_ENABLE_FIFO);
    serial_out(UART_LCR, 0);
    if (status1 == UART_IIR_FIFO_ENABLED_16550A &&
        status2 == (UART_IIR_64BYTE_FIFO | UART_IIR_FIFO_ENABLED_16550A))
        return PORT_16750;

    /* XScale：IER bit6（UUE）可写 */
    iersave = serial_in(UART_IER);
    serial_out(UART_IER, iersave & ~UART_IER_UUE);
    if (!(serial_in(UART_IER) & UART_IER_UUE)) {
        serial_out(UART_IER, iersave | UART_IER_UUE);
        if (serial_in(UART_IER) & UART_IER_UUE)
            return PORT_XSCALE;
    }
    serial_out(UART_IER, iersave);

    g_obs.fifo_count = size_fifo();
    if (g_obs.fifo_count == 64)
        type = PORT_U6_16550A;
    return type;
}

/* skip_test 对应 UPF_SKIP_TEST（x86 COM1-COM3 带，COM4 不带）；
 * variants 对应 CONFIG_SERIAL_8250_16550A_VARIANTS */
static enum port_type autoconfig(int skip_test, int variants)
{
    unsigned scratch, scratch2, scratch3, status1, save_mcr, save_lcr;
    enum port_type type;

    memset(&g_obs, 0, sizeof(g_obs));
    g_obs.fifo_count = -1;

    scratch = serial_in(UART_IER);
    serial_out(UART_IER, 0);
    scratch2 = serial_in(UART_IER) & UART_IER_ALL_INTR;
    serial_out(UART_IER, UART_IER_ALL_INTR);
    scratch3 = serial_in(UART_IER) & UART_IER_ALL_INTR;
    serial_out(UART_IER, scratch);
    if (scratch2 != 0 || scratch3 != UART_IER_ALL_INTR)
        return PORT_UNKNOWN;

    save_mcr = serial_in(UART_MCR);
    save_lcr = serial_in(UART_LCR);

    if (!skip_test) {
        serial_out(UART_MCR, UART_MCR_LOOP | UART_MCR_OUT2 | UART_MCR_RTS);
        status1 = serial_in(UART_MSR) & UART_MSR_STATUS_BITS;
        serial_out(UART_MCR, save_mcr);
        if (status1 != (UART_MSR_DCD | UART_MSR_CTS))
            return PORT_UNKNOWN;
    }

    serial_out(UART_LCR, UART_LCR_CONF_MODE_B);
    serial_out(UART_EFR, 0);
    serial_out(UART_LCR, 0);
    serial_out(UART_FCR, UART_FCR_ENABLE_FIFO);

    switch (serial_in(UART_IIR) & UART_IIR_FIFO_ENABLED) {
    case UART_IIR_FIFO_ENABLED_8250:   type = PORT_8250;   break;
    case UART_IIR_FIFO_ENABLED_16550:  type = PORT_16550;  break;
    case UART_IIR_FIFO_ENABLED_16550A: type = autoconfig_16550a(variants); break;
    default:                           type = PORT_UNKNOWN; break;
    }

    serial_out(UART_LCR, save_lcr);
    return type;
}

/* ------------------------------------------------------------------ */

static struct serial8250 g_uart;
static int g_space_calls;

static void count_space(void *opaque)
{
    (void)opaque;
    g_space_calls++;
}

static void fresh_uart(void)
{
    /* 输出指向 /dev/null 的等价物：回环之外 THR 写出的字节没人关心 */
    serial8250_init(&g_uart, -1);
    serial8250_attach(NULL, &g_uart, SERIAL_COM1_BASE, SERIAL_COM1_IRQ);
}

static void check_probe(int skip_test, int variants)
{
    enum port_type t;

    fresh_uart();
    t = autoconfig(skip_test, variants);
    CHECK(t == PORT_16550A, "skip_test=%d variants=%d: probed as %s, want 16550A",
          skip_test, variants, type_name(t));
}

/* 接收一侧的契约：放不下的输入不收（由送的一方留着），FIFO 腾出空间时
 * 通知送的一方。判据是 serial8250.h 里 serial8250_receive 和 rx_space 的
 * 约定：返回值少于 len 的部分没有进 FIFO，之后每次腾出空间都有通知，
 * 否则送的一方停住、guest 永远等不到剩下的输入 */
static void check_rx_backpressure(void)
{
    uint8_t in[SERIAL_RX_BUF + 64];
    size_t i, n, cap = SERIAL_RX_BUF - 1;
    int bad = 0;

    for (i = 0; i < sizeof(in); i++)
        in[i] = (uint8_t)(i * 7 + 1);

    T_CASE("input longer than the FIFO: the rest is left to the sender");
    fresh_uart();
    g_uart.rx_space = count_space;
    g_space_calls = 0;
    n = serial8250_receive(&g_uart, in, sizeof(in));
    CHECK(n == cap, "accepted %zu of %zu bytes, want %zu", n, sizeof(in), cap);
    CHECK(serial8250_receive(&g_uart, in + n, sizeof(in) - n) == 0,
          "a full FIFO still accepted input");

    T_CASE("every RBR read makes room and notifies; bytes come out in order");
    for (i = 0; i < 3; i++) {
        int before = g_space_calls;
        unsigned v = serial_in(UART_RX);

        CHECK(v == in[i], "byte %zu: read 0x%02x, want 0x%02x", i, v, in[i]);
        CHECK(g_space_calls > before, "RBR read %zu freed a slot without notifying", i);
    }
    n = serial8250_receive(&g_uart, in + cap, sizeof(in) - cap);
    CHECK(n == 3, "after 3 reads accepted %zu bytes, want 3", n);
    for (i = 3; i < cap + 3; i++) {
        unsigned v = serial_in(UART_RX);

        if (v != in[i] && !bad++)
            CHECK(0, "byte %zu: read 0x%02x, want 0x%02x", i, v, in[i]);
    }
    CHECK(!(serial_in(UART_LSR) & UART_LSR_DR), "FIFO not empty after reading all");

    T_CASE("clearing the receive FIFO notifies");
    serial8250_receive(&g_uart, in, sizeof(in));
    g_space_calls = 0;
    serial_out(UART_FCR, UART_FCR_ENABLE_FIFO | UART_FCR_CLEAR_RCVR);
    CHECK(g_space_calls > 0, "FCR clear freed the FIFO without notifying");
    CHECK(serial8250_receive(&g_uart, in, sizeof(in)) == cap,
          "cleared FIFO did not take a full load");

    T_CASE("loopback disconnects the input; leaving loopback notifies");
    fresh_uart();
    g_uart.rx_space = count_space;
    serial_out(UART_MCR, UART_MCR_LOOP);
    CHECK(serial8250_receive(&g_uart, in, 4) == 0, "input accepted in loopback mode");
    g_space_calls = 0;
    serial_out(UART_MCR, UART_MCR_OUT2);
    CHECK(g_space_calls > 0, "leaving loopback did not notify");
    CHECK(serial8250_receive(&g_uart, in, 4) == 4, "input refused after loopback");

    T_CASE("machine reset empties the FIFO and notifies");
    serial8250_receive(&g_uart, in, sizeof(in));
    g_space_calls = 0;
    serial8250_reset(&g_uart);
    CHECK(g_space_calls > 0, "reset emptied the FIFO without notifying");
    CHECK(!(serial_in(UART_LSR) & UART_LSR_DR), "FIFO not empty after reset");
}

static int g_pending_calls;

static void count_pending(void *opaque)
{
    (void)opaque;
    g_pending_calls++;
}

/* Linux 8250_port.c 的 serial8250_tx_chars：来一次 THRI 就写 16 个字节，中间不看 LSR。返回写了几轮 */
static int guest_writes_while_thre(uint8_t *next)
{
    int rounds, i;

    for (rounds = 0; rounds < 10000 && serial_in(UART_LSR) & UART_LSR_THRE; rounds++)
        for (i = 0; i < 16; i++)
            serial_out(UART_TX, (*next)++);
    return rounds;
}

/* 发送一侧的契约（serial8250.h）：没有 out_fd 时字节等着被取走，满了就撤下 THRE，取走之后用
 * THRI 中断把 guest 叫回来。guest 只按 THRE 写的话，一个字节也不能丢 */
static void check_tx_backpressure(void)
{
    uint8_t out[SERIAL_TX_BUF + 64], next = 0, want = 0;
    size_t i, n;
    int bad = 0;

    T_CASE("output waits to be taken; pending is reported once");
    fresh_uart();
    g_uart.tx_pending = count_pending;
    g_pending_calls = 0;
    serial_out(UART_MCR, UART_MCR_OUT2);
    serial_out(UART_TX, 'a');
    serial_out(UART_TX, 'b');
    CHECK(g_pending_calls == 1, "reported %d times, want 1", g_pending_calls);
    CHECK((serial_in(UART_LSR) & (UART_LSR_THRE | UART_LSR_TEMT)) == UART_LSR_THRE,
          "LSR 0x%02x with two bytes on their way, want THRE without TEMT", serial_in(UART_LSR));
    n = serial8250_take_output(&g_uart, out, sizeof(out));
    CHECK(n == 2 && out[0] == 'a' && out[1] == 'b', "took %zu bytes, want the 2 written", n);
    CHECK(serial_in(UART_LSR) & UART_LSR_TEMT, "TEMT still clear after everything was taken");
    serial_out(UART_TX, 'c');
    CHECK(g_pending_calls == 2, "output after an empty buffer was not reported");
    serial8250_take_output(&g_uart, out, sizeof(out));

    T_CASE("a full buffer clears THRE and holds the interrupt back until bytes are taken");
    serial_out(UART_IER, UART_IER_THRI);
    n = 16 * (size_t)guest_writes_while_thre(&next);
    CHECK(n <= SERIAL_TX_BUF && n + 16 > SERIAL_TX_BUF, "stopped after %zu bytes of %d", n,
          SERIAL_TX_BUF);
    CHECK((serial_in(UART_IIR) & 0x0f) == UART_IIR_NO_INT, "THRI pending with a full buffer");
    serial_out(UART_IER, 0);
    serial_out(UART_IER, UART_IER_THRI);
    CHECK((serial_in(UART_IIR) & 0x0f) == UART_IIR_NO_INT, "enabling THRI made a full buffer empty");
    CHECK(serial8250_take_output(&g_uart, out, 16) == 16, "could not take 16 bytes");
    CHECK((serial_in(UART_IIR) & 0x0f) == UART_IIR_THRI, "no THRI after room was made");
    guest_writes_while_thre(&next);

    T_CASE("everything written while THRE was set comes out in order");
    for (i = 0; i < 16; i++)
        if (out[i] != want++)
            bad++;
    while ((n = serial8250_take_output(&g_uart, out, 100)) > 0)
        for (i = 0; i < n; i++)
            if (out[i] != want++)
                bad++;
    CHECK(!bad && want == next, "%d wrong bytes, ended at 0x%02x, want 0x%02x", bad, want, next);

    T_CASE("machine reset keeps what the guest has sent");
    serial_out(UART_TX, 'x');
    serial8250_reset(&g_uart);
    n = serial8250_take_output(&g_uart, out, sizeof(out));
    CHECK(n == 1 && out[0] == 'x', "took %zu bytes after the reset, want 1", n);
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();

    T_CASE("VARIANTS=n, COM1 (UPF_SKIP_TEST): 16550A");
    check_probe(1, 0);

    T_CASE("VARIANTS=n, COM4 (LOOP test runs): 16550A");
    check_probe(0, 0);

    T_CASE("VARIANTS=y, COM1: full variant probe still ends at 16550A");
    check_probe(1, 1);

    T_CASE("VARIANTS=y, COM4: LOOP test + variant probe");
    check_probe(0, 1);

    /* 中间结果单独断言：型号碰巧对了但走错分支时也要报出来 */
    T_CASE("LCR=0xBF: offset 2 still reads IIR, never 0 (no EFR)");
    fresh_uart();
    autoconfig(1, 1);
    CHECK(g_obs.efr_mode_a != 0, "LCR=0x80 offset 2 read 0x%02x, want non-zero IIR",
          g_obs.efr_mode_a);
    CHECK(g_obs.efr_mode_b != 0, "LCR=0xBF offset 2 read 0x%02x, want non-zero IIR",
          g_obs.efr_mode_b);
    CHECK(g_obs.fifo_count >= 0 && g_obs.fifo_count != 64,
          "size_fifo() returned %d, want executed and != 64", g_obs.fifo_count);

    T_CASE("after the probe LOOP is off and LCR is restored");
    fresh_uart();
    autoconfig(1, 1);
    CHECK((serial_in(UART_MCR) & UART_MCR_LOOP) == 0, "MCR.LOOP left set: 0x%02x",
          serial_in(UART_MCR));
    CHECK(serial_in(UART_LCR) == 0, "LCR not restored: 0x%02x", serial_in(UART_LCR));

    check_rx_backpressure();
    check_tx_backpressure();

    return T_SUMMARY();
}
