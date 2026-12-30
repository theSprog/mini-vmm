# Makefile — mini-vmm，基于 KVM 的极简 VMM
#
# 源文件和单元测试都自动收集：src/ 下的 .c 编进 VMM，tests/unit/ 下的 *_test.c 各是一个测试
# 程序，新增文件不用改这里。
#
# 验收测试不放在这里，见 tests/ 目录和下面的 make test。

CC      := gcc
AS      := as
LD      := ld
AR      := ar
OBJCOPY := objcopy

CFLAGS  := -Wall -Wextra -Wno-unused-parameter -O2 -g -std=gnu11 -Iinclude
LDFLAGS := -pthread
LDLIBS  := -lm

BUILD   := build

# 除了 VMM 还有几个独立的小程序，和它用同一份代码。HELPERS 是程序名，MAIN_程序名 是它的 main 所
# 在的文件；其余的文件是大家共用的
VMM_MAIN := src/main.c
HELPERS  := vhost-user-blk rss-load xdp-load vduse-blk
MAIN_vhost-user-blk := src/vhost/user_blk_main.c
MAIN_rss-load       := src/net/rss_load_main.c
MAIN_xdp-load       := src/net/xdp_load_main.c
MAIN_vduse-blk      := src/vduse/blk_main.c

ALL_SRCS := $(shell find src -name '*.c' | LC_ALL=C sort)
# 目录的修改时间在增删文件时才变。链接和打包把它们列为前提，删掉一个源文件之后产物里才不会
# 还留着它：剩下的对象文件都没有变，只看它们的话 make 认为不用重做
SRC_DIRS := $(shell find src -type d)
LIB_SRCS := $(filter-out $(VMM_MAIN) $(foreach h,$(HELPERS),$(MAIN_$(h))),$(ALL_SRCS))
SRCS     := $(VMM_MAIN) $(LIB_SRCS)

OBJS := $(patsubst src/%.c,$(BUILD)/%.o,$(SRCS))
DEPS := $(patsubst src/%.c,$(BUILD)/%.d,$(ALL_SRCS))

PROGRAMS := $(BUILD)/vmm $(addprefix $(BUILD)/,$(HELPERS))

PAYLOADS := $(BUILD)/payload16.bin $(BUILD)/payload64.bin $(BUILD)/serial64.bin \
            $(BUILD)/virtio_bad_driver.elf $(BUILD)/virtio_fuzz.elf

.PHONY: all clean cc-json

all: $(PROGRAMS) $(PAYLOADS)

$(BUILD)/vmm: $(OBJS) $(SRC_DIRS)
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(LDLIBS)

# 独立的小程序从静态库链接，只带上它用到的文件
$(foreach h,$(HELPERS),$(eval $(BUILD)/$(h): $(patsubst src/%.c,$(BUILD)/%.o,$(MAIN_$(h)))))
$(addprefix $(BUILD)/,$(HELPERS)): $(BUILD)/libvmm.a
	$(CC) $(LDFLAGS) -o $@ $(filter %.o,$^) $< $(LDLIBS)

# 库是 thin archive：只记对象文件的路径，不复制内容。先删旧的再建，改名或删掉的源文件才不会
# 留在里面
$(BUILD)/libvmm.a: $(patsubst src/%.c,$(BUILD)/%.o,$(LIB_SRCS)) $(SRC_DIRS)
	@rm -f $@
	$(AR) rcsT $@ $(filter %.o,$^)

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

$(BUILD)/vmm-asan: $(ASAN_OBJS) $(SRC_DIRS)
	$(CC) $(CFLAGS_TEST) $(LDFLAGS) -o $@ $(ASAN_OBJS) $(LDLIBS)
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

compile_commands.json: Makefile $(SRC_DIRS)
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
#   make test              默认集合：除 fuzz 外的全部
#   make test linux-boot   只跑一个 suite（e2e suite 以里程碑 ID 命名）
#   make test unit fuzz    跑多个
#   make test all          默认集合 + fuzz
#   make test-list         列出所有 suite
#
# 分工延续 tests/README.md 那条：make 负责“把要跑的东西编出来”，
# tests/ 负责“判断产物对不对”。所以这里只有构建规则和一次转发，
# 断言逻辑一行都不放在 Makefile 里。

# suite 名向 tests/run.py 要：Makefile 另抄一份的话，新
# suite 漏抄时 `make test X` 把 X 当成别的 goal，run.py 收不到参数就跑全部
# suite。只在命令行里有 test 时才问，别的 make 调用不多起一个 shell。
ifneq ($(filter test,$(MAKECMDGOALS)),)
TEST_SUITES := $(shell ./tests/run.py --names)
# 拼错的名字要在这里就停下：留给 make 的话，它会先跑完默认集合才报没有这个目标，名字恰好是一个
# 目录时还会当成已经做好
TEST_UNKNOWN := $(filter-out test $(TEST_SUITES),$(MAKECMDGOALS))
ifneq ($(TEST_UNKNOWN),)
$(error no such suite: $(TEST_UNKNOWN) (make test-list shows them))
endif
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
               -fsanitize=address,undefined,float-cast-overflow -fno-sanitize-recover=all \
               -fno-omit-frame-pointer

FUZZ_CC     := clang
FUZZ_CFLAGS := -Wall -Wextra -Wno-unused-parameter -O1 -g -std=gnu11 \
               -Iinclude -Itests/fuzz \
               -fsanitize=fuzzer,address,undefined,float-cast-overflow -fno-sanitize-recover=all \
               -fno-omit-frame-pointer

# 单元测试：tests/unit/NAME_test.c 编成 build/tests/NAME_test。名字以 _threads_test 结尾的是多
# 线程测试，用 ThreadSanitizer 编译，其余用 ASan 和 UBSan
THREAD_TESTS := $(patsubst tests/unit/%.c,%,$(wildcard tests/unit/*_threads_test.c))
UNIT_TESTS   := $(filter-out $(THREAD_TESTS),$(patsubst tests/unit/%.c,%,$(wildcard tests/unit/*_test.c)))
UNIT_BINS    := $(addprefix $(BUILD)/tests/,$(UNIT_TESTS) $(THREAD_TESTS) boot_tables_test_noalign)

# 同一份 boot_tables_test 编两遍，理由和 fuzz 那两个 target 一样：
# 严格版负责报出未对齐访问这类未定义行为（unit suite 用它），
# 关掉 alignment 检查的版本负责让 iasl 这个外部 oracle 还能跑起来
# （tables suite 用它）。否则一处 UB 会把一整类判据全挡在门外。
CFLAGS_TEST_NOALIGN := $(CFLAGS_TEST) -fno-sanitize=alignment

FUZZ_BINS := $(BUILD)/fuzz/elf_loader_fuzz \
             $(BUILD)/fuzz/bzimage_fuzz \
             $(BUILD)/fuzz/elf_loader_fuzz_noalign \
             $(BUILD)/fuzz/bzimage_fuzz_noalign \
             $(BUILD)/fuzz/virtqueue_fuzz \
             $(BUILD)/fuzz/usernet_fuzz \
             $(BUILD)/fuzz/frame_reader_fuzz

# 为什么每个加载器有两个 target：
# 严格版一旦发现未对齐访问就立刻终止（-fno-sanitize-recover），这在
# x86 上虽然跑得通、但确实是 C 标准里的未定义行为，值得单独报出来。
# 问题是它会把 fuzz 预算全部消耗在同一个浅层发现上，越界和整数溢出这些
# 更值钱的目标反而永远探不到。所以再编一份关掉 alignment 检查的，
# 用它去跑长时间的深度探索；ASan 与其余 UBSan 检查都还在。
FUZZ_CFLAGS_NOALIGN := $(FUZZ_CFLAGS) -fno-sanitize=alignment

# 每个测试和静态库链接，链接器只取它用到的文件，测试自己定义的替身优先于库里的同名函数。替身
# 和库里同一个文件的其他函数同时被用到时报重复定义：这时把那个文件里被用到的函数全部换成替
# 身，或者全部不换。
#
# 库里的对象文件和 vmm-asan 共用，每个文件只编译一次。变异测试靠这一点才跑得快：一个 mutant
# 只需要重编被改的那个文件再链接。测试需要额外的对象文件时加一条前提，需要额外的链接选项时
# 设 LDFLAGS_TEST
$(BUILD)/tests/%.o: tests/unit/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST) -MMD -MP -c -o $@ $<

$(BUILD)/asan/libvmm.a: $(patsubst src/%.c,$(BUILD)/asan/%.o,$(LIB_SRCS)) $(SRC_DIRS)
	@rm -f $@
	$(AR) rcsT $@ $(filter %.o,$^)

$(addprefix $(BUILD)/tests/,$(UNIT_TESTS)): %: %.o $(BUILD)/asan/libvmm.a
	$(CC) $(CFLAGS_TEST) -o $@ $(filter %.o,$^) $(filter %.a,$^) -lpthread $(LDLIBS) $(LDFLAGS_TEST)

$(BUILD)/tests/mem_test: $(BUILD)/tests/mem_mutants.o
$(BUILD)/tests/io_bus_test: $(BUILD)/tests/io_bus_mutants.o
$(BUILD)/tests/virtio_net_test: LDFLAGS_TEST := -Wl,--wrap=vq_kick_enable
$(BUILD)/tests/virtio_faults_test: LDFLAGS_TEST := -Wl,--wrap=clock_gettime,--wrap=timerfd_settime

# 多线程测试的对象文件单独放在 build/tsan/，因为 ThreadSanitizer 和 ASan 不能用在同一个程序里。
# -Wno-tsan：它不认识单独的 fence，会把靠 fence 建立的次序当成没有，也就是只会误报、不会漏
# 报；virtqueue 的 fence 两边都是原子访问，不会误报
CFLAGS_TSAN := $(patsubst -fsanitize=%,-fsanitize=thread,$(CFLAGS_TEST)) -Wno-tsan
$(BUILD)/tsan/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TSAN) -MMD -MP -c -o $@ $<

$(BUILD)/tsan/libvmm.a: $(patsubst %.c,$(BUILD)/tsan/%.o,$(LIB_SRCS)) $(SRC_DIRS)
	@rm -f $@
	$(AR) rcsT $@ $(filter %.o,$^)

$(addprefix $(BUILD)/tests/,$(THREAD_TESTS)): $(BUILD)/tests/%: $(BUILD)/tsan/tests/unit/%.o \
                                              $(BUILD)/tsan/libvmm.a
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TSAN) -o $@ $^ -lpthread $(LDLIBS)

$(BUILD)/tests/boot_tables_test_noalign: tests/unit/boot_tables_test.c \
                                         src/boot/mptable.c src/boot/acpi.c \
                                         src/boot/zeropage.c src/boot/aml.c src/mem.c src/mem_plug.c \
                                         src/mem_backend.c src/opts.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_TEST_NOALIGN) -o $@ $(filter %.c,$^)

$(BUILD)/fuzz/virtqueue_fuzz: tests/fuzz/virtqueue_fuzz.c src/virtio/virtqueue.c \
                              src/virtio/virtqueue_packed.c
	@mkdir -p $(dir $@)
	$(FUZZ_CC) $(FUZZ_CFLAGS) -o $@ $(filter %.c,$^)

$(BUILD)/fuzz/usernet_fuzz: tests/fuzz/usernet_fuzz.c $(wildcard src/usernet/*.c)
	@mkdir -p $(dir $@)
	$(FUZZ_CC) $(FUZZ_CFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

$(BUILD)/fuzz/frame_reader_fuzz: tests/fuzz/frame_reader_fuzz.c src/net/frame_reader.c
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

-include $(wildcard $(BUILD)/tests/*.d) $(patsubst %.c,$(BUILD)/tsan/%.d,$(LIB_SRCS) \
         $(addprefix tests/unit/,$(addsuffix .c,$(THREAD_TESTS))))

# fuzz target 直接编 src/ 下的 .c，不经过 .o 和依赖文件，所以把全部头文件列为前提：头文件
# 一改就重编，免得测试拿旧布局跑。
HDRS := $(shell find include tests/unit tests/fuzz -name "*.h")
$(BUILD)/tests/boot_tables_test_noalign $(FUZZ_BINS): $(HDRS)

# 没有 clang 就不构建 fuzz target，fuzz suite 会自己 SKIP 并说明原因。
HAVE_FUZZ_CC := $(shell command -v $(FUZZ_CC) 2>/dev/null)

TEST_PREREQ := $(PROGRAMS) $(PAYLOADS) $(UNIT_BINS)
ifneq ($(HAVE_FUZZ_CC),)
TEST_PREREQ += $(FUZZ_BINS)
endif

.PHONY: test test-list tests-clean print-unit-bins $(TEST_SEL_NOOP)

test: $(TEST_PREREQ)
	@./tests/run.py $(TEST_SEL)

# tests/offline/unit.sh 从这里取要跑的单元测试
print-unit-bins:
	@echo $(notdir $(UNIT_BINS))

test-list:
	@./tests/run.py --list

tests-clean:
	rm -rf $(BUILD)/tests $(BUILD)/fuzz
