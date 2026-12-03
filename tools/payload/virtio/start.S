/* tools/payload/virtio/start.S — virtio payload 的入口
 *
 * payload 是一个 ELF64，用 --mode linux 装载：PC 平台的 PCI 总线和中断控制器
 * 都在，64 位启动协议把 CPU 放在长模式、恒等映射低 1 GiB，rsi 指向
 * boot_params。--initrd 是必填参数，给任意非空文件即可。
 *
 * 中断始终关着，也没有 IDT：payload 只轮询，任何异常都会变成 triple fault，
 * VMM 以 SHUTDOWN 退出，测试看得见。
 */
    .code64
    .section .text.start, "ax"
    .globl _start
_start:
    cli
    cld
    leaq    stack_top(%rip), %rsp
    xorl    %ebp, %ebp
    movq    %rsi, %rdi
    call    payload_start
1:  hlt
    jmp     1b

    .section .bss
    .balign 16
    .skip   0x10000
stack_top:

    .section .note.GNU-stack, "", @progbits
