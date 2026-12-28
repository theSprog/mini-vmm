# tests/mutants/event-loop.py — 里程碑 event-loop 的源码变异体，由 tests/mutate.py 读取
#
# I/O 线程的名字、stdin 不能 poll 时的降级、Ctrl-A x 的退出都只有让真实
# VMM 启动、读 /proc 和往 stdin 写字节才看得出来，所以这里全是 e2e
# mutant（suite=）：
#   tests/mutate.py event-loop

LOOP = "src/io/event_loop.c"
STDIO = "src/chardev/stdio.c"

MUTANTS = [
    dict(
        name="io-thread-name-missing",
        breaks="the I/O thread is named io, as seen in /proc/<pid>/task/<tid>/comm",
        file=LOOP,
        old="    pthread_setname_np(pthread_self(), l->name);\n",
        new="    ;\n",
        suite="event-loop",
        case="threads at the shell prompt: vmm, io, one per vCPU; input and Ctrl-A x via io",
    ),
    dict(
        name="epoll-eperm-not-unsupported",
        breaks="a stdin that epoll cannot watch (regular file or /dev/null) disables input "
               "instead of failing the VMM",
        file=LOOP,
        old="        if (errno == EPERM)\n            return VMM_ERR_UNSUPPORTED;\n",
        new="        if (0)\n            return VMM_ERR_UNSUPPORTED;\n",
        suite="event-loop",
        case="stdin is /dev/null: input disabled with a reason, guest still boots",
    ),
    dict(
        name="ctrl-a-x-not-recognized",
        breaks="Ctrl-A x terminates the VMM",
        file=STDIO,
        old="        if (b == 'x' || b == 'X')\n            return false;\n",
        new="        if (b == 'y' || b == 'Y')\n            return false;\n",
        suite="event-loop",
        case="threads at the shell prompt: vmm, io, one per vCPU; input and Ctrl-A x via io",
    ),
]
