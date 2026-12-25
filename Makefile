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
	src/mem.c src/mem_plug.c \
	src/mem_backend.c \
	src/vm.c \
	src/vcpu.c \
	src/cpuid.c \
	src/io_bus.c \
	src/lock.c \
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
	src/io/iothread.c \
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
	src/virtio/mem.c \
	src/virtio/mem_device.c \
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
	src/lock.c \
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

# suite 名只在 tests/run.py 里维护，这里向它要：Makefile 另抄一份的话，新
# suite 漏抄时 `make test X` 把 X 当成别的 goal，run.py 收不到参数就跑全部
# suite。只在命令行里有 test 时才问，别的 make 调用不多起一个 shell。
ifneq ($(filter test,$(MAKECMDGOALS)),)
TEST_SUITES := $(shell ./tests/run.py --names)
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
             $(BUILD)/tests/mem_plug_test \
             $(BUILD)/tests/mem_backend_test \
             $(BUILD)/tests/lock_test \
             $(BUILD)/tests/io_bus_test \
             $(BUILD)/tests/serial8250_test \
             $(BUILD)/tests/event_loop_test \
             $(BUILD)/tests/iothread_test \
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
             $(BUILD)/tests/virtio_threads_test \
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
             $(BUILD)/tests/virtio_mem_test \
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

# 一个单元测试：$(call unit_test,名字,除 tests/unit/名字.c 以外的源文件)
#
# src/ 下的文件用 build/asan/ 里的对象文件，和 vmm-asan 共用，每个文件只编译一次。变异测试
# 靠这一点才跑得快：一个 mutant 只需要重编被改的那个文件再链接。需要额外的链接选项时给
# 目标设 LDFLAGS_TEST
$(BUILD)/tests/%.o: tests/unit/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -MMD -MP -c -o $@ $<

test_objs = $(patsubst tests/unit/%.c,$(BUILD)/tests/%.o,$(patsubst src/%.c,$(BUILD)/asan/%.o,$(1)))
define unit_test
$(BUILD)/tests/$(1): $(call test_objs,tests/unit/$(1).c $(2))
	$$(CC) $$(CFLAGS_TEST) -o $$@ $$^ -lpthread $$(LDFLAGS_TEST)
UNIT_OBJS += $(call test_objs,tests/unit/$(1).c $(2))
endef

# 多线程的单元测试：参数同上，用 ThreadSanitizer 编译。它和 ASan 不能用在同一个程序里，所以
# 对象文件单独放在 build/tsan/。-Wno-tsan：它不认识单独的 fence，会把靠 fence 建立的次序当
# 成没有，也就是只会误报、不会漏报；virtqueue 的 fence 两边都是原子访问，不会误报
CFLAGS_TSAN := $(patsubst -fsanitize=%,-fsanitize=thread,$(CFLAGS_TEST)) -Wno-tsan
$(BUILD)/tsan/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TSAN) -MMD -MP -c -o $@ $<

tsan_objs = $(patsubst %.c,$(BUILD)/tsan/%.o,$(1))
define thread_test
$(BUILD)/tests/$(1): $(call tsan_objs,tests/unit/$(1).c $(2))
	@mkdir -p $$(dir $$@)
	$$(CC) $$(CFLAGS_TSAN) -o $$@ $$^ -lpthread
UNIT_OBJS += $(call tsan_objs,tests/unit/$(1).c $(2))
endef

$(eval $(call unit_test,boot_tables_test,src/boot/mptable.c src/boot/acpi.c src/boot/zeropage.c \
        src/boot/aml.c src/mem.c src/mem_plug.c src/mem_backend.c src/opts.c))

$(BUILD)/tests/boot_tables_test_noalign: tests/unit/boot_tables_test.c \
                                         src/boot/mptable.c src/boot/acpi.c \
                                         src/boot/zeropage.c src/boot/aml.c src/mem.c src/mem_plug.c \
                                         src/mem_backend.c src/opts.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST_NOALIGN) -o $@ $(filter %.c,$^)

$(eval $(call unit_test,mem_test,tests/unit/mem_mutants.c src/mem.c src/mem_plug.c src/mem_backend.c src/opts.c))
$(eval $(call unit_test,mem_plug_test,src/mem.c src/mem_plug.c src/mem_backend.c src/opts.c))
$(eval $(call unit_test,mem_backend_test,src/mem_backend.c src/opts.c))
$(eval $(call unit_test,lock_test,src/lock.c))
$(eval $(call unit_test,io_bus_test,tests/unit/io_bus_mutants.c src/io_bus.c src/lock.c \
        src/vcpu.c))
$(eval $(call unit_test,serial8250_test,src/lock.c src/devices/serial8250.c))
$(eval $(call unit_test,event_loop_test,src/io/event_loop.c))
$(eval $(call unit_test,iothread_test,src/io/iothread.c src/io/event_loop.c src/backend.c src/opts.c))
$(eval $(call unit_test,pci_bus_test,src/lock.c src/pci/pci.c src/pci/msi.c src/devices/pci_test.c \
        src/io_bus.c))
$(eval $(call unit_test,opts_test,src/opts.c))
$(eval $(call unit_test,netdev_test,src/net/netdev.c src/backend.c src/net/tap.c src/opts.c \
        src/io/event_loop.c))
$(eval $(call unit_test,blockdev_test,src/block/blockdev.c src/backend.c src/opts.c))
$(eval $(call unit_test,e1000_test,src/lock.c src/devices/e1000.c src/opts.c))
$(eval $(call unit_test,ahci_test,src/devices/ahci.c src/block/blockdev.c src/backend.c \
        src/opts.c))
$(eval $(call unit_test,edu_test,src/lock.c src/devices/edu.c src/opts.c))
$(eval $(call unit_test,smp_test,src/smp.c))
$(eval $(call unit_test,aml_test,src/boot/aml.c))
$(eval $(call unit_test,monitor_test,src/monitor.c src/io/event_loop.c src/unix_listen.c))
$(eval $(call unit_test,gdb_test,src/gdb/rsp.c src/gdb/x86.c))
$(eval $(call unit_test,acpi_pm_test,src/devices/acpi_pm.c))
$(eval $(call unit_test,ioapic_test,src/devices/ioapic.c))
$(eval $(call unit_test,pic_test,src/devices/i8259.c))
$(eval $(call unit_test,pit_test,src/devices/i8254.c))
$(eval $(call unit_test,kvm_stats_test,src/kvm_stats.c))
$(eval $(call unit_test,kvm_msr_test,src/kvm_wrappers.c))
$(eval $(call unit_test,cpuid_test,src/cpuid.c))
$(eval $(call unit_test,gsi_route_test,src/lock.c src/devices/gsi_route.c))
$(eval $(call unit_test,virtio_pci_test,src/pci/pci.c src/pci/msi.c src/io_bus.c src/lock.c \
        src/virtio/virtio.c $(VQ_SRCS) src/virtio/pci_transport.c src/virtio/mmio_transport.c \
        src/virtio/bind.c src/virtio/rng.c src/opts.c))
$(eval $(call unit_test,virtio_mmio_test,src/virtio/mmio_transport.c src/virtio/bind.c \
        src/virtio/pci_transport.c src/pci/pci.c src/pci/msi.c src/io_bus.c src/lock.c \
        src/virtio/virtio.c $(VQ_SRCS) src/virtio/rng.c src/opts.c))
$(eval $(call thread_test,virtio_threads_test,src/pci/pci.c src/pci/msi.c src/io_bus.c \
        src/lock.c src/io/event_loop.c src/virtio/virtio.c $(VQ_SRCS) \
        src/virtio/pci_transport.c src/opts.c))
$(eval $(call unit_test,virtio_blk_test,src/virtio/blk.c src/virtio/blk_device.c \
        src/virtio/virtio.c $(VQ_SRCS) src/block/blockdev.c src/backend.c src/lock.c \
        src/opts.c))

FUSE_SRCS := src/fs/fuse_server.c src/fs/hostdir.c src/iov.c

$(eval $(call unit_test,hostdir_test,src/fs/hostdir.c))
$(eval $(call unit_test,fuse_server_test,$(FUSE_SRCS)))
$(eval $(call unit_test,virtio_fs_test,src/virtio/fs.c src/virtio/fs_config.c src/virtio/msgq.c \
        $(FUSE_SRCS) src/virtio/virtio.c $(VQ_SRCS) src/lock.c))

P9_SRCS := src/fs/p9_server.c src/fs/hostdir.c src/iov.c

$(eval $(call unit_test,p9_server_test,$(P9_SRCS)))
$(eval $(call unit_test,virtio_9p_test,src/virtio/p9.c src/virtio/msgq.c $(P9_SRCS) \
        src/virtio/virtio.c $(VQ_SRCS) src/lock.c))

SCSI_SRCS := src/scsi/target.c src/scsi/disk.c src/iov.c

$(eval $(call unit_test,scsi_test,$(SCSI_SRCS) src/block/blockdev.c src/backend.c src/opts.c))
$(eval $(call unit_test,virtio_scsi_test,src/virtio/scsi.c src/virtio/msgq.c $(SCSI_SRCS) \
        src/virtio/virtio.c $(VQ_SRCS) src/lock.c))
$(eval $(call unit_test,virtio_pmem_test,src/virtio/pmem.c src/virtio/msgq.c src/iov.c \
        src/virtio/virtio.c $(VQ_SRCS) src/lock.c src/opts.c))
$(eval $(call unit_test,virtio_mem_test,src/virtio/mem.c src/virtio/mem_device.c src/mem.c \
        src/mem_plug.c src/mem_backend.c src/virtio/msgq.c src/iov.c src/virtio/virtio.c \
        $(VQ_SRCS) src/lock.c src/opts.c))
$(eval $(call unit_test,virtio_balloon_test,src/virtio/balloon.c src/virtio/balloon_device.c \
        src/iov.c src/virtio/virtio.c $(VQ_SRCS) src/lock.c src/opts.c))
$(eval $(call unit_test,virtio_vsock_test,src/virtio/vsock.c src/vsock/conn.c src/iov.c \
        src/virtio/virtio.c $(VQ_SRCS) src/lock.c))
$(eval $(call unit_test,vsock_uds_test,src/lock.c src/vsock/uds.c src/unix_listen.c))
$(BUILD)/tests/virtio_net_test: LDFLAGS_TEST := -Wl,--wrap=vq_kick_enable
$(eval $(call unit_test,virtio_net_test,src/virtio/net.c src/virtio/virtio.c $(VQ_SRCS) \
        src/lock.c src/opts.c))
$(eval $(call unit_test,virtio_serial_test,src/virtio/serial.c src/virtio/virtio.c $(VQ_SRCS) \
        src/lock.c src/opts.c))
$(eval $(call unit_test,chardev_test,src/chardev/chardev.c src/chardev/socket.c \
        src/chardev/stdio.c src/backend.c src/opts.c src/unix_listen.c))
$(eval $(call unit_test,vdpa_test,src/vhost/vdpa.c src/vhost/vhost.c src/pci/pci.c src/pci/msi.c \
        src/io_bus.c src/lock.c src/virtio/virtio.c $(VQ_SRCS) src/virtio/pci_transport.c \
        src/opts.c))
$(eval $(call unit_test,vhost_net_test,src/vhost/net.c src/vhost/vhost.c src/virtio/net.c \
        src/virtio/virtio.c $(VQ_SRCS) src/lock.c src/opts.c))
$(eval $(call unit_test,vhost_vsock_test,src/vhost/vsock.c src/vhost/vhost.c src/virtio/virtio.c \
        $(VQ_SRCS) src/lock.c))
$(eval $(call unit_test,vhost_user_test,src/vhost/user.c src/vhost/user_msg.c \
        src/vhost/user_blk.c src/vhost/user_fs.c src/virtio/fs_config.c src/vhost/vhost.c \
        src/virtio/virtio.c $(VQ_SRCS) src/lock.c))
$(eval $(call unit_test,vhost_user_backend_test,src/vhost/user_backend.c src/vhost/user_msg.c \
        src/virtio/blk.c src/virtio/virtio.c $(VQ_SRCS) src/block/blockdev.c src/backend.c \
        src/lock.c src/opts.c))
$(eval $(call unit_test,virtqueue_test,$(VQ_SRCS)))
$(eval $(call unit_test,virtqueue_packed_test,$(VQ_SRCS)))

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

-include $(sort $(UNIT_OBJS:.o=.d))

# fuzz target 直接编 src/ 下的 .c，不经过 .o 和依赖文件，所以把全部头文件列为前提：头文件
# 一改就重编，免得测试拿旧布局跑。
HDRS := $(wildcard include/*.h include/*/*.h tests/unit/*.h tests/fuzz/*.h)
$(BUILD)/tests/boot_tables_test_noalign $(FUZZ_BINS): $(HDRS)

# 没有 clang 就不构建 fuzz target，fuzz suite 会自己 SKIP 并说明原因。
HAVE_FUZZ_CC := $(shell command -v $(FUZZ_CC) 2>/dev/null)

TEST_PREREQ := $(BUILD)/vmm $(BUILD)/vhost-user-blk $(PAYLOADS) $(UNIT_BINS)
ifneq ($(HAVE_FUZZ_CC),)
TEST_PREREQ += $(FUZZ_BINS)
endif

.PHONY: test test-list tests-clean print-unit-bins $(TEST_SEL_NOOP)

test: $(TEST_PREREQ)
	@./tests/run.py $(TEST_SEL)

# tests/offline/unit.sh 从这里取要跑的单元测试，清单只在 UNIT_BINS 一处维护：
# 手写第二份清单时，新加的测试会被构建却从来不跑
print-unit-bins:
	@echo $(notdir $(UNIT_BINS))

test-list:
	@./tests/run.py --list

tests-clean:
	rm -rf $(BUILD)/tests $(BUILD)/fuzz
