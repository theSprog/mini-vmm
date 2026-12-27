/* tests/unit/gdbstub_threads_test.c — gdbstub 线程在 VM 结束时怎样了结连接
 *
 * 链接真实的 gdb/gdbstub.c 和 rsp.c，gdb 是一个普通的 TCP 客户端，KVM 和 vCPU 是替身。
 *
 * 判据来源：GDB 手册附录 E.3 Stop Reply Packets：gdb 在等停止应答时，目标结束要用 W 告诉它；
 * 连接直接断开的话，它报的是 Remote connection closed。
 * 协议的其余部分由 gdb_test 测，真实的 gdb 和 guest 由 e2e 的 gdbstub 套件测。
 */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include "vmm.h"
#include "memory.h"
#include "kvm_wrappers.h"
#include "smp.h"
#include "gdb/gdbstub.h"
#include "harness.h"

/* ---- 替身 ---- */

static unsigned g_port;

void vmm_log(int level, const char *file, int line_no, const char *fmt, ...)
{
    char line[256];
    va_list ap;
    char *p;

    (void)level; (void)file; (void)line_no;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    p = strstr(line, "listening on 127.0.0.1:");
    if (p)
        g_port = (unsigned)atoi(strchr(p, ':') + 1);
}

int kvm_check_extension(int kvm_fd, int cap) { (void)kvm_fd; (void)cap; return 1; }
int kvm_set_guest_debug(int fd, const struct kvm_guest_debug *d)
{ (void)fd; (void)d; return VMM_OK; }
int kvm_get_regs(int fd, struct kvm_regs *r) { (void)fd; (void)r; abort(); }
int kvm_set_regs(int fd, const struct kvm_regs *r) { (void)fd; (void)r; abort(); }
int kvm_get_sregs(int fd, struct kvm_sregs *s) { (void)fd; (void)s; abort(); }
int kvm_get_fpu(int fd, struct kvm_fpu *f) { (void)fd; (void)f; abort(); }
int kvm_translate(int fd, uint64_t gva, uint64_t *gpa)
{ (void)fd; (void)gva; (void)gpa; abort(); }
enum gpa_status gpa_to_hva(struct vmm_vm *vm, uint64_t gpa, uint64_t len, void **hva)
{ (void)vm; (void)gpa; (void)len; (void)hva; abort(); }
void vcpu_kick(struct vmm_vcpu *v) { (void)v; }
void vm_request_stop(struct vmm_vm *vm) { (void)vm; abort(); }

/* ---- 一个 VM 和连着它的 gdb ---- */

static struct vmm_vm  g_vm;
static struct kvm_run g_run;
static int            g_gdb;

/* 唯一的 vCPU 一直算作停稳（should_stop），所以不需要 vCPU 线程 */
static void vm_with_gdb(int exit_code)
{
    struct sockaddr_in sa = { .sin_family = AF_INET };

    memset(&g_vm, 0, sizeof(g_vm));
    g_vm.nr_vcpus = 1;
    g_vm.run_state = VM_RUNNING;
    g_vm.exit_code = exit_code;
    g_vm.vcpus[0].vm = &g_vm;
    g_vm.vcpus[0].run = &g_run;
    g_vm.vcpus[0].should_stop = true;
    CHECK(gdbstub_init(&g_vm, 0) == VMM_OK, "the stub starts");
    sa.sin_port = htons((uint16_t)g_port);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    g_gdb = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(connect(g_gdb, (struct sockaddr *)&sa, sizeof(sa)) == 0, "gdb connects");
}

/* 发一个包，等到 stub 确认收到（+）。确认之后它才处理命令，所以 vCont 的效果还要再等：线程处理完
 * 这一段输入才会回到 poll，之后的唤醒都看得到会话在运行 */
static void gdb_send(const char *packet)
{
    char ack = 0;

    CHECK(send(g_gdb, packet, strlen(packet), MSG_NOSIGNAL) == (ssize_t)strlen(packet), "send");
    CHECK(read(g_gdb, &ack, 1) == 1 && ack == '+', "acknowledged");
}

/* 从现在到连接断开收到的全部内容 */
static const char *gdb_rest(void)
{
    static char buf[256];
    size_t len = 0;
    ssize_t n;

    while (len < sizeof(buf) - 1 && (n = read(g_gdb, buf + len, sizeof(buf) - 1 - len)) > 0)
        len += (size_t)n;
    buf[len] = 0;
    close(g_gdb);
    return buf;
}

static void vm_ends(void)
{
    __atomic_store_n(&g_vm.run_state, VM_STOPPED, __ATOMIC_SEQ_CST);
}

int main(int argc, char **argv)
{
    const char *got;

    T_MAIN_BEGIN();
    T_HANG_GUARD(20);

    T_CASE("the VM ends while gdb waits: W with the exit code");
    vm_with_gdb(3);
    gdb_send("$vCont;c#a8");
    vm_ends();
    gdbstub_vm_stopping(g_vm.gdb);
    got = gdb_rest();
    CHECK(!strcmp(got, "$W03#ba"), "got \"%s\"", got);
    gdbstub_destroy(&g_vm);

    /* VM 结束和要线程退出的两次唤醒写的是同一个 eventfd，线程醒得晚时只看到一次 */
    T_CASE("the stub is told to leave before it has seen the end: W all the same");
    vm_with_gdb(0);
    gdb_send("$vCont;c#a8");
    vm_ends();
    gdbstub_destroy(&g_vm);
    got = gdb_rest();
    CHECK(!strcmp(got, "$W00#b7"), "got \"%s\"", got);

    T_CASE("gdb is not waiting for a stop: the connection just closes");
    vm_with_gdb(0);
    gdb_send("$qC#b4");
    vm_ends();
    gdbstub_destroy(&g_vm);
    got = gdb_rest();
    CHECK(!strchr(got, 'W'), "got \"%s\"", got);

    T_CASE("the VM never ran: the stub leaves without a report");
    vm_with_gdb(0);
    gdb_send("$vCont;c#a8");
    gdbstub_destroy(&g_vm);
    got = gdb_rest();
    CHECK(!strcmp(got, ""), "got \"%s\"", got);

    return T_SUMMARY();
}
