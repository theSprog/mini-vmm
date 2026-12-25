# Makefile — mini-vmm，基于 KVM 的极简 VMM
#
# 新增的源文件要加进下面的 SRCS（或 VUBLK_SRCS）才会被编译和链接。
#
# 验收测试不放在这里，见 tests/ 目录和下面的 make test。

CC      := gcc
AS      := as
LD      := ld
OBJCOPY := objcopy

CFLAGS  := -Wall -Wextra -Wno-unused-parameter -O2 -g -std=gnu11 -Iinclude
LDFLAGS := -pthread

BUILD   := build

SRCS := \
	src/log.c \
	src/kvm_wrappers.c \
	src/mem.c \
	src/mem_backend.c \
	src/vm.c \
	src/vcpu.c \
	src/cpuid.c \
	src/io_bus.c \
	src/io_lock.c \
	src/main.c \
	src/machine.c \
	src/config.c \
	src/arch/arch_detect.c \
	src/arch/amd/svm.c \
	src/boot/gdt_pgtable.c \
	src/boot/payload.c \
	src/boot/linux_boot.c \
	src/devices/debug_port.c \
	src/devices/serial8250.c \
	src/devices/irqchip.c \
	src/devices/split_irqchip.c \
	src/devices/gsi_route.c \
	src/devices/ioapic.c \
	src/devices/i8259.c \
	src/devices/i8254.c \
	src/devices/i8042.c \
	src/boot/elf_loader.c \
	src/boot/bzimage.c \
	src/boot/image_file.c \
	src/boot/kernel_loader.c \
	src/boot/zeropage.c \
	src/boot/mptable.c \
	src/boot/acpi.c \
	src/power.c \
	src/devices/acpi_pm.c \
	src/boot/aml.c \
	src/pci/pci.c \
	src/pci/msi.c \
	src/pci/pci_monitor.c \
	src/devices/e1000.c \
	src/devices/ahci.c \
	src/devices/pci_test.c \
	src/devices/edu.c \
	src/devices/device.c \
	src/devices/hotplug.c \
	src/chardev/chardev.c \
	src/chardev/chardev_monitor.c \
	src/chardev/socket.c \
	src/chardev/stdio.c \
	src/backend.c \
	src/net/netdev.c \
	src/net/tap.c \
	src/block/blockdev.c \
	src/opts.c \
	src/devices/rtc.c \
	src/devices/pvpanic.c \
	src/io/event_loop.c \
	src/kvm_stats.c \
	src/exit_stats.c \
	src/smp.c \
	src/reset.c \
	src/gdb/rsp.c \
	src/gdb/x86.c \
	src/gdb/gdbstub.c \
	src/monitor.c \
	src/monitor_cmds.c \
	src/virtio/virtqueue.c \
	src/virtio/virtqueue_packed.c \
	src/virtio/virtio.c \
	src/virtio/pci_transport.c \
	src/virtio/mmio_transport.c \
	src/virtio/bind.c \
	src/virtio/rng.c \
	src/virtio/blk.c \
	src/virtio/blk_device.c \
	src/virtio/msgq.c \
	src/virtio/p9.c \
	src/virtio/p9_device.c \
	src/scsi/target.c \
	src/scsi/disk.c \
	src/virtio/scsi.c \
	src/virtio/scsi_device.c \
	src/virtio/balloon.c \
	src/virtio/balloon_device.c \
	src/virtio/pmem.c \
	src/virtio/fs.c \
	src/virtio/fs_config.c \
	src/virtio/fs_device.c \
	src/fs/fuse_server.c \
	src/fs/hostdir.c \
	src/fs/p9_server.c \
	src/iov.c \
	src/virtio/net.c \
	src/virtio/serial.c \
	src/virtio/serial_monitor.c \
	src/virtio/vsock.c \
	src/virtio/vsock_device.c \
	src/vsock/conn.c \
	src/vsock/uds.c \
	src/unix_listen.c \
	src/vhost/vhost.c \
	src/vhost/net.c \
	src/vhost/vsock.c \
	src/vhost/vdpa.c \
	src/vhost/user_msg.c \
	src/vhost/user.c \
	src/vhost/user_blk.c \
	src/vhost/user_fs.c

# build/vhost-user-blk：独立的磁盘后端进程，virtio 和块后端的代码与 VMM 是同一份
VUBLK_SRCS := \
	src/log.c \
	src/opts.c \
	src/io_lock.c \
	src/backend.c \
	src/block/blockdev.c \
	src/io/event_loop.c \
	src/virtio/virtqueue.c \
	src/virtio/virtqueue_packed.c \
	src/virtio/virtio.c \
	src/virtio/blk.c \
	src/vhost/user_msg.c \
	src/vhost/user_backend.c \
	src/vhost/user_blk_main.c

ALL_SRCS := $(sort $(SRCS) $(VUBLK_SRCS))

OBJS := $(patsubst src/%.c,$(BUILD)/%.o,$(SRCS))
VUBLK_OBJS := $(patsubst src/%.c,$(BUILD)/%.o,$(VUBLK_SRCS))
DEPS := $(patsubst src/%.c,$(BUILD)/%.d,$(ALL_SRCS))

PAYLOADS := $(BUILD)/payload16.bin $(BUILD)/payload64.bin $(BUILD)/serial64.bin \
            $(BUILD)/virtio_bad_driver.elf $(BUILD)/virtio_fuzz.elf

.PHONY: all clean cc-json

all: $(BUILD)/vmm $(BUILD)/vhost-user-blk $(PAYLOADS)

$(BUILD)/vmm: $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $^

$(BUILD)/vhost-user-blk: $(VUBLK_OBJS)
	$(CC) $(LDFLAGS) -o $@ $^

$(BUILD)/%.o: src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

# -MMD 生成的依赖文件必须 include 进来，改了头文件才会重编用到它的 .o。
# 漏掉的话，改结构体布局后只有改过的 .c 按新布局编译，其余 .o 还按旧
# 偏移访问同一个结构体，链接照样成功，运行时读到错位的字段。
-include $(DEPS)

# ---- payload ----
# 链接用 -n：关掉页对齐，代码段保持只读可执行。-N 也关页对齐，但会把代码段
# 标成可写，binutils 2.39 起 ld 对这种 RWX 段报警告。载荷不改写自己的代码，
# 两者产出的 .bin 字节相同。
# 16 位载荷用 --32 汇编（.code16 需要 32 位目标），链接到 0x0。
$(BUILD)/payload16.elf: tools/payload/real_mode_stub.S
	@mkdir -p $(dir $@)
	$(AS) --32 -o $(BUILD)/payload16.o $<
	$(LD) -m elf_i386 -n -e _start -Ttext 0x0 -o $@ $(BUILD)/payload16.o

# 64 位载荷链接到 0x300000，和 VMM 里的 PAYLOAD_LONG_GPA 保持一致。
$(BUILD)/payload64.elf: tools/payload/long_mode_stub.S
	@mkdir -p $(dir $@)
	$(AS) --64 -o $(BUILD)/payload64.o $<
	$(LD) -m elf_x86_64 -n -e _start -Ttext 0x300000 -o $@ $(BUILD)/payload64.o

# 串口测试载荷，和 payload64 一样放 0x300000，用 cpp 预处理 #define。
$(BUILD)/serial64.elf: tools/payload/serial_stub.S
	@mkdir -p $(dir $@)
	$(CC) -c -o $(BUILD)/serial64.o $<
	$(LD) -m elf_x86_64 -n -e _start -Ttext 0x300000 -o $@ $(BUILD)/serial64.o

$(BUILD)/%.bin: $(BUILD)/%.elf
	$(OBJCOPY) -O binary $< $@

# virtio payload 是 C 写的 ELF64，用 --mode linux 装载（见
# tools/payload/virtio/start.S）。没有 IDT 和 SSE 状态，所以只用通用寄存器；
# -ffreestanding 之下编译器仍会生成 memset/memcpy 调用，lib.c 提供了它们，
# -fno-tree-loop-distribute-patterns 防止编译器把它们自己的循环又变成调用。
# 直接用 $(LD) 而不经 $(CC) 链接，理由是发行版可以把 cc 的默认链接器换成
# 不支持链接脚本的那种。
VIRTIO_PAYLOAD_CFLAGS := -Wall -Wextra -O2 -g -std=gnu11 -ffreestanding -fno-builtin \
                         -fno-pic -mno-red-zone -mgeneral-regs-only -fno-stack-protector \
                         -fcf-protection=none -fno-asynchronous-unwind-tables \
                         -fno-tree-loop-distribute-patterns
$(BUILD)/virtio_payload/%.o: tools/payload/virtio/%.c tools/payload/virtio/lib.h
	@mkdir -p $(dir $@)
	$(CC) $(VIRTIO_PAYLOAD_CFLAGS) -c -o $@ $<

$(BUILD)/virtio_payload/start.o: tools/payload/virtio/start.S
	@mkdir -p $(dir $@)
	$(CC) -c -o $@ $<

.SECONDARY: $(addprefix $(BUILD)/virtio_payload/,bad_driver.o fuzz.o)
$(BUILD)/virtio_%.elf: $(BUILD)/virtio_payload/start.o $(BUILD)/virtio_payload/%.o \
                       $(BUILD)/virtio_payload/lib.o tools/payload/virtio/payload.lds
	$(LD) -n -T tools/payload/virtio/payload.lds -o $@ $(filter %.o,$^)

# 带 ASan/UBSan 的 VMM，给 guest 侧的 fuzz 用。标志和单元测试一致；对象文件
# 单独放，不和正常构建混
ASAN_OBJS := $(patsubst src/%.c,$(BUILD)/asan/%.o,$(SRCS))
$(BUILD)/asan/%.o: src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -MMD -MP -c -o $@ $<

$(BUILD)/vmm-asan: $(ASAN_OBJS)
	$(CC) $(CFLAGS_TEST) $(LDFLAGS) -o $@ $^
-include $(ASAN_OBJS:.o=.d)

# ---- compile_commands.json ----
#
# 给 clangd / ccls / IDE 用的编译数据库。
#
# 这里是直接从源文件列表生成，而不是用 bear/compiledb 之类的工具去
# 拦截真实编译过程。原因有两个：一是不引入额外依赖，服务器上现装
# bear 未必顺手；二是本项目的编译命令是完全均一的（同一份 CFLAGS，
# 没有 per-file 的特殊开关），拦截真实构建并不会得到更多信息。
#
# 如果哪天出现 per-file 的编译差异（比如某个文件要单独关优化），
# 就该换成：bear -- make -B
#
# 注意：clangd 会用这里的 CFLAGS 去解析头文件，所以 -Iinclude 必须在，
# 否则跳转到 "vmm.h" 会失败。
cc-json: compile_commands.json

compile_commands.json: Makefile
	@echo '[' > $@
	@first=1; for f in $(ALL_SRCS); do \
		obj="$(BUILD)/$${f#src/}"; obj="$${obj%.c}.o"; \
		if [ $$first -eq 0 ]; then echo ',' >> $@; fi; \
		first=0; \
		printf '  {\n    "directory": "%s",\n    "file": "%s",\n    "output": "%s",\n    "arguments": [' \
			"$(CURDIR)" "$(CURDIR)/$$f" "$(CURDIR)/$$obj" >> $@; \
		sep=''; \
		for a in $(CC) $(CFLAGS) -c -o "$$obj" "$$f"; do \
			printf '%s"%s"' "$$sep" "$$a" >> $@; sep=', '; \
		done; \
		printf ']\n  }' >> $@; \
	done
	@echo '' >> $@
	@echo ']' >> $@
	@echo "generated $@ ($(words $(ALL_SRCS)) entries)"

clean:
	rm -rf $(BUILD) compile_commands.json
# ---- 验收测试 ----
#
#   make test              默认集合：unit negctl tables gshell milestones kbump 加所有 e2e
#   make test linux-boot   只跑一个 suite（e2e suite 以里程碑 ID 命名）
#   make test unit fuzz    跑多个
#   make test all          默认集合 + fuzz
#   make test-list         列出所有 suite
#
# 分工延续 tests/README.md 那条：make 负责“把要跑的东西编出来”，
# tests/ 负责“判断产物对不对”。所以这里只有构建规则和一次转发，
# 断言逻辑一行都不放在 Makefile 里。

# suite 名只在 tests/run.sh 里维护，这里向它要：Makefile 另抄一份的话，新
# suite 漏抄时 `make test X` 把 X 当成别的 goal，run.sh 收不到参数就跑全部
# suite。只在命令行里有 test 时才问，别的 make 调用不多起一个 shell。
ifneq ($(filter test,$(MAKECMDGOALS)),)
TEST_SUITES := $(shell ./tests/run.sh --names)
endif

# `make test smp` 里的 smp 对 make 来说也是一个 goal，不声明的话
# 会报 "No rule to make target 'smp'"。all 例外——它是真实目标。
TEST_SEL      := $(filter $(TEST_SUITES),$(MAKECMDGOALS))
TEST_SEL_NOOP := $(filter-out all,$(TEST_SEL))
ifneq ($(TEST_SEL_NOOP),)
$(TEST_SEL_NOOP):
	@:
endif

# 单元测试一律带 ASan + UBSan。-fno-sanitize-recover=all 是关键：
# 默认 UBSan 只打一行警告然后继续跑，退出码仍是 0，等于没测。
CFLAGS_TEST := -Wall -Wextra -Wno-unused-parameter -O1 -g -std=gnu11 \
               -Iinclude -Itests/unit \
               -fsanitize=address,undefined -fno-sanitize-recover=all \
               -fno-omit-frame-pointer

FUZZ_CC     := clang
FUZZ_CFLAGS := -Wall -Wextra -Wno-unused-parameter -O1 -g -std=gnu11 \
               -Iinclude -Itests/fuzz \
               -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all \
               -fno-omit-frame-pointer

# virtqueue 的两种 ring 格式在同一个接口后面，用到 virtqueue 的测试两个都要链
VQ_SRCS := src/virtio/virtqueue.c src/virtio/virtqueue_packed.c

UNIT_BINS := $(BUILD)/tests/boot_tables_test \
             $(BUILD)/tests/boot_tables_test_noalign \
             $(BUILD)/tests/mem_test \
             $(BUILD)/tests/mem_backend_test \
             $(BUILD)/tests/io_bus_test \
             $(BUILD)/tests/serial8250_test \
             $(BUILD)/tests/event_loop_test \
             $(BUILD)/tests/kvm_stats_test \
             $(BUILD)/tests/kvm_msr_test \
             $(BUILD)/tests/cpuid_test \
             $(BUILD)/tests/gsi_route_test \
             $(BUILD)/tests/pci_bus_test \
             $(BUILD)/tests/opts_test \
             $(BUILD)/tests/netdev_test \
             $(BUILD)/tests/blockdev_test \
             $(BUILD)/tests/e1000_test \
             $(BUILD)/tests/ahci_test \
             $(BUILD)/tests/edu_test \
             $(BUILD)/tests/aml_test \
             $(BUILD)/tests/gdb_test \
             $(BUILD)/tests/monitor_test \
             $(BUILD)/tests/ioapic_test \
             $(BUILD)/tests/pic_test \
             $(BUILD)/tests/pit_test \
             $(BUILD)/tests/acpi_pm_test \
             $(BUILD)/tests/virtqueue_test \
             $(BUILD)/tests/virtqueue_packed_test \
             $(BUILD)/tests/virtio_pci_test \
             $(BUILD)/tests/virtio_mmio_test \
             $(BUILD)/tests/virtio_blk_test \
             $(BUILD)/tests/hostdir_test \
             $(BUILD)/tests/fuse_server_test \
             $(BUILD)/tests/virtio_fs_test \
             $(BUILD)/tests/p9_server_test \
             $(BUILD)/tests/virtio_9p_test \
             $(BUILD)/tests/smp_test \
             $(BUILD)/tests/scsi_test \
             $(BUILD)/tests/virtio_scsi_test \
             $(BUILD)/tests/virtio_balloon_test \
             $(BUILD)/tests/virtio_pmem_test \
             $(BUILD)/tests/virtio_vsock_test \
             $(BUILD)/tests/vsock_uds_test \
             $(BUILD)/tests/virtio_net_test \
             $(BUILD)/tests/virtio_serial_test \
             $(BUILD)/tests/chardev_test \
             $(BUILD)/tests/vdpa_test \
             $(BUILD)/tests/vhost_net_test \
             $(BUILD)/tests/vhost_vsock_test \
             $(BUILD)/tests/vhost_user_test \
             $(BUILD)/tests/vhost_user_backend_test

# 同一份 boot_tables_test 编两遍，理由和 fuzz 那两个 target 一样：
# 严格版负责报出未对齐访问这类未定义行为（unit suite 用它），
# 关掉 alignment 检查的版本负责让 iasl 这个外部 oracle 还能跑起来
# （tables suite 用它）。否则一处 UB 会把一整类判据全挡在门外。
CFLAGS_TEST_NOALIGN := $(CFLAGS_TEST) -fno-sanitize=alignment

FUZZ_BINS := $(BUILD)/fuzz/elf_loader_fuzz \
             $(BUILD)/fuzz/bzimage_fuzz \
             $(BUILD)/fuzz/elf_loader_fuzz_noalign \
             $(BUILD)/fuzz/bzimage_fuzz_noalign \
             $(BUILD)/fuzz/virtqueue_fuzz

# 为什么每个加载器有两个 target：
# 严格版一旦发现未对齐访问就立刻终止（-fno-sanitize-recover），这在
# x86 上虽然跑得通、但确实是 C 标准里的未定义行为，值得单独报出来。
# 问题是它会把 fuzz 预算全部消耗在同一个浅层发现上，越界和整数溢出这些
# 更值钱的目标反而永远探不到。所以再编一份关掉 alignment 检查的，
# 用它去跑长时间的深度探索；ASan 与其余 UBSan 检查都还在。
FUZZ_CFLAGS_NOALIGN := $(FUZZ_CFLAGS) -fno-sanitize=alignment

$(BUILD)/tests/boot_tables_test: tests/unit/boot_tables_test.c \
                                 src/boot/mptable.c src/boot/acpi.c \
                                 src/boot/zeropage.c src/boot/aml.c src/mem.c \
                                 src/mem_backend.c src/opts.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^)

$(BUILD)/tests/boot_tables_test_noalign: tests/unit/boot_tables_test.c \
                                         src/boot/mptable.c src/boot/acpi.c \
                                         src/boot/zeropage.c src/boot/aml.c src/mem.c \
                                         src/mem_backend.c src/opts.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST_NOALIGN) -o $@ $(filter %.c,$^)

$(BUILD)/tests/mem_test: tests/unit/mem_test.c tests/unit/mem_mutants.c \
                         src/mem.c src/mem_backend.c src/opts.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^)

$(BUILD)/tests/mem_backend_test: tests/unit/mem_backend_test.c src/mem_backend.c src/opts.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^)

$(BUILD)/tests/io_bus_test: tests/unit/io_bus_test.c \
                            tests/unit/io_bus_mutants.c src/io_bus.c \
                            src/io_lock.c src/vcpu.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^) -lpthread

$(BUILD)/tests/serial8250_test: tests/unit/serial8250_test.c \
                                src/devices/serial8250.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^) -lpthread

$(BUILD)/tests/event_loop_test: tests/unit/event_loop_test.c \
                                src/io/event_loop.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^) -lpthread

$(BUILD)/tests/pci_bus_test: tests/unit/pci_bus_test.c src/pci/pci.c src/pci/msi.c \
                             src/devices/pci_test.c src/io_bus.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^) -lpthread

$(BUILD)/tests/opts_test: tests/unit/opts_test.c src/opts.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^)

$(BUILD)/tests/netdev_test: tests/unit/netdev_test.c src/net/netdev.c src/backend.c \
                            src/net/tap.c src/opts.c src/io/event_loop.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^) -lpthread

$(BUILD)/tests/blockdev_test: tests/unit/blockdev_test.c src/block/blockdev.c src/backend.c \
                              src/opts.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^)

$(BUILD)/tests/e1000_test: tests/unit/e1000_test.c src/devices/e1000.c src/opts.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^) -lpthread

$(BUILD)/tests/ahci_test: tests/unit/ahci_test.c src/devices/ahci.c src/block/blockdev.c src/backend.c src/opts.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^)

$(BUILD)/tests/edu_test: tests/unit/edu_test.c src/devices/edu.c src/opts.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^) -lpthread

$(BUILD)/tests/smp_test: tests/unit/smp_test.c src/smp.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^) -lpthread

$(BUILD)/tests/aml_test: tests/unit/aml_test.c src/boot/aml.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^)

$(BUILD)/tests/monitor_test: tests/unit/monitor_test.c src/monitor.c \
                             src/io/event_loop.c src/unix_listen.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^) -lpthread

$(BUILD)/tests/gdb_test: tests/unit/gdb_test.c src/gdb/rsp.c src/gdb/x86.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^)

$(BUILD)/tests/acpi_pm_test: tests/unit/acpi_pm_test.c src/devices/acpi_pm.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^)

$(BUILD)/tests/ioapic_test: tests/unit/ioapic_test.c src/devices/ioapic.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^)

$(BUILD)/tests/pic_test: tests/unit/pic_test.c src/devices/i8259.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^)

$(BUILD)/tests/pit_test: tests/unit/pit_test.c src/devices/i8254.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^)

$(BUILD)/tests/kvm_stats_test: tests/unit/kvm_stats_test.c src/kvm_stats.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^)

$(BUILD)/tests/kvm_msr_test: tests/unit/kvm_msr_test.c src/kvm_wrappers.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^)

$(BUILD)/tests/cpuid_test: tests/unit/cpuid_test.c src/cpuid.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^)

$(BUILD)/tests/gsi_route_test: tests/unit/gsi_route_test.c src/devices/gsi_route.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^) -lpthread

$(BUILD)/tests/virtio_pci_test: tests/unit/virtio_pci_test.c src/pci/pci.c src/pci/msi.c src/io_bus.c \
                                src/io_lock.c src/virtio/virtio.c $(VQ_SRCS) \
                                src/virtio/pci_transport.c src/virtio/mmio_transport.c \
                                src/virtio/bind.c src/virtio/rng.c src/opts.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^) -lpthread

$(BUILD)/tests/virtio_mmio_test: tests/unit/virtio_mmio_test.c src/virtio/mmio_transport.c \
                                 src/virtio/bind.c src/virtio/pci_transport.c src/pci/pci.c \
                                 src/pci/msi.c src/io_bus.c src/io_lock.c src/virtio/virtio.c \
                                 $(VQ_SRCS) src/virtio/rng.c src/opts.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^) -lpthread

$(BUILD)/tests/virtio_blk_test: tests/unit/virtio_blk_test.c src/virtio/blk.c \
                                src/virtio/blk_device.c \
                                src/virtio/virtio.c $(VQ_SRCS) \
                                src/block/blockdev.c src/backend.c src/io_lock.c src/opts.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^) -lpthread

FUSE_SRCS := src/fs/fuse_server.c src/fs/hostdir.c src/iov.c

$(BUILD)/tests/hostdir_test: tests/unit/hostdir_test.c src/fs/hostdir.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^) -lpthread

$(BUILD)/tests/fuse_server_test: tests/unit/fuse_server_test.c $(FUSE_SRCS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^)

$(BUILD)/tests/virtio_fs_test: tests/unit/virtio_fs_test.c src/virtio/fs.c src/virtio/fs_config.c \
                               src/virtio/msgq.c $(FUSE_SRCS) src/virtio/virtio.c $(VQ_SRCS) \
                               src/io_lock.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^) -lpthread

P9_SRCS := src/fs/p9_server.c src/fs/hostdir.c src/iov.c

$(BUILD)/tests/p9_server_test: tests/unit/p9_server_test.c $(P9_SRCS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^)

$(BUILD)/tests/virtio_9p_test: tests/unit/virtio_9p_test.c src/virtio/p9.c src/virtio/msgq.c \
                               $(P9_SRCS) src/virtio/virtio.c $(VQ_SRCS) src/io_lock.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^) -lpthread

SCSI_SRCS := src/scsi/target.c src/scsi/disk.c src/iov.c

$(BUILD)/tests/scsi_test: tests/unit/scsi_test.c $(SCSI_SRCS) src/block/blockdev.c src/backend.c \
                          src/opts.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^)

$(BUILD)/tests/virtio_scsi_test: tests/unit/virtio_scsi_test.c src/virtio/scsi.c src/virtio/msgq.c \
                                 $(SCSI_SRCS) src/virtio/virtio.c $(VQ_SRCS) src/io_lock.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^) -lpthread

$(BUILD)/tests/virtio_pmem_test: tests/unit/virtio_pmem_test.c src/virtio/pmem.c src/virtio/msgq.c \
                                 src/iov.c src/virtio/virtio.c $(VQ_SRCS) src/io_lock.c src/opts.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^) -lpthread

$(BUILD)/tests/virtio_balloon_test: tests/unit/virtio_balloon_test.c src/virtio/balloon.c \
                                    src/virtio/balloon_device.c src/iov.c src/virtio/virtio.c \
                                    $(VQ_SRCS) src/io_lock.c src/opts.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^) -lpthread

$(BUILD)/tests/virtio_vsock_test: tests/unit/virtio_vsock_test.c src/virtio/vsock.c src/vsock/conn.c \
                                  src/iov.c src/virtio/virtio.c $(VQ_SRCS) src/io_lock.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^) -lpthread

$(BUILD)/tests/vsock_uds_test: tests/unit/vsock_uds_test.c src/vsock/uds.c src/unix_listen.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^) -lpthread

$(BUILD)/tests/virtio_net_test: tests/unit/virtio_net_test.c src/virtio/net.c \
                                src/virtio/virtio.c $(VQ_SRCS) \
                                src/io_lock.c src/opts.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^) -lpthread -Wl,--wrap=vq_kick_enable

$(BUILD)/tests/virtio_serial_test: tests/unit/virtio_serial_test.c src/virtio/serial.c \
                                   src/virtio/virtio.c $(VQ_SRCS) src/io_lock.c src/opts.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^) -lpthread

$(BUILD)/tests/chardev_test: tests/unit/chardev_test.c src/chardev/chardev.c \
                             src/chardev/socket.c src/chardev/stdio.c src/backend.c src/opts.c \
                             src/unix_listen.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^) -lpthread

$(BUILD)/tests/vdpa_test: tests/unit/vdpa_test.c src/vhost/vdpa.c src/vhost/vhost.c \
                         src/pci/pci.c src/pci/msi.c src/io_bus.c src/io_lock.c \
                         src/virtio/virtio.c $(VQ_SRCS) src/virtio/pci_transport.c \
                         src/opts.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^) -lpthread

$(BUILD)/tests/vhost_net_test: tests/unit/vhost_net_test.c src/vhost/net.c src/vhost/vhost.c \
                              src/virtio/net.c src/virtio/virtio.c $(VQ_SRCS) \
                              src/io_lock.c src/opts.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^) -lpthread

$(BUILD)/tests/vhost_vsock_test: tests/unit/vhost_vsock_test.c src/vhost/vsock.c src/vhost/vhost.c \
                                src/virtio/virtio.c $(VQ_SRCS) src/io_lock.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^) -lpthread

$(BUILD)/tests/vhost_user_test: tests/unit/vhost_user_test.c tests/unit/vhost_user_wire.h \
                               src/vhost/user.c src/vhost/user_msg.c src/vhost/user_blk.c \
                               src/vhost/user_fs.c src/virtio/fs_config.c \
                               src/vhost/vhost.c src/virtio/virtio.c $(VQ_SRCS) src/io_lock.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^) -lpthread

$(BUILD)/tests/vhost_user_backend_test: tests/unit/vhost_user_backend_test.c \
                               tests/unit/vhost_user_wire.h \
                               src/vhost/user_backend.c src/vhost/user_msg.c \
                               src/virtio/blk.c src/virtio/virtio.c $(VQ_SRCS) \
                               src/block/blockdev.c src/backend.c src/io_lock.c src/opts.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^) -lpthread

$(BUILD)/tests/virtqueue_test: tests/unit/virtqueue_test.c $(VQ_SRCS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^)

$(BUILD)/tests/virtqueue_packed_test: tests/unit/virtqueue_packed_test.c $(VQ_SRCS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.c,$^)

$(BUILD)/fuzz/virtqueue_fuzz: tests/fuzz/virtqueue_fuzz.c $(VQ_SRCS)
	@mkdir -p $(dir $@)
	$(FUZZ_CC) $(FUZZ_CFLAGS) -o $@ $(filter %.c,$^)

$(BUILD)/fuzz/elf_loader_fuzz: tests/fuzz/elf_loader_fuzz.c \
                               src/boot/elf_loader.c src/boot/image_file.c
	@mkdir -p $(dir $@)
	$(FUZZ_CC) $(FUZZ_CFLAGS) -o $@ $(filter %.c,$^)

$(BUILD)/fuzz/bzimage_fuzz: tests/fuzz/bzimage_fuzz.c src/boot/bzimage.c \
                            src/boot/image_file.c
	@mkdir -p $(dir $@)
	$(FUZZ_CC) $(FUZZ_CFLAGS) -o $@ $(filter %.c,$^)

$(BUILD)/fuzz/elf_loader_fuzz_noalign: tests/fuzz/elf_loader_fuzz.c \
                                       src/boot/elf_loader.c \
                                       src/boot/image_file.c
	@mkdir -p $(dir $@)
	$(FUZZ_CC) $(FUZZ_CFLAGS_NOALIGN) -o $@ $(filter %.c,$^)

$(BUILD)/fuzz/bzimage_fuzz_noalign: tests/fuzz/bzimage_fuzz.c \
                                    src/boot/bzimage.c src/boot/image_file.c
	@mkdir -p $(dir $@)
	$(FUZZ_CC) $(FUZZ_CFLAGS_NOALIGN) -o $@ $(filter %.c,$^)

# 测试和 fuzz target 直接编 src/ 下的 .c，不经过 .o 和依赖文件，所以
# 把全部头文件列为前提：头文件一改就重编，免得测试拿旧布局跑。
HDRS := $(wildcard include/*.h include/*/*.h tests/unit/*.h tests/fuzz/*.h)
$(UNIT_BINS) $(FUZZ_BINS): $(HDRS)

# 没有 clang 就不构建 fuzz target，fuzz suite 会自己 SKIP 并说明原因。
HAVE_FUZZ_CC := $(shell command -v $(FUZZ_CC) 2>/dev/null)

TEST_PREREQ := $(BUILD)/vmm $(BUILD)/vhost-user-blk $(PAYLOADS) $(UNIT_BINS)
ifneq ($(HAVE_FUZZ_CC),)
TEST_PREREQ += $(FUZZ_BINS)
endif

.PHONY: test test-list tests-clean print-unit-bins $(TEST_SEL_NOOP)

test: $(TEST_PREREQ)
	@./tests/run.sh $(TEST_SEL)

# tests/offline/unit.sh 从这里取要跑的单元测试，清单只在 UNIT_BINS 一处维护：
# 手写第二份清单时，新加的测试会被构建却从来不跑
print-unit-bins:
	@echo $(notdir $(UNIT_BINS))

test-list:
	@./tests/run.sh --list

tests-clean:
	rm -rf $(BUILD)/tests $(BUILD)/fuzz
