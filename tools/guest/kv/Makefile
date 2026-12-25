# tools/guest/kv/Makefile — 编译 virtio-kv 驱动模块和用户态程序
#
#   make            virtio_kv.ko，kvctl（逐个请求），kvcheck（并发检查）
#   make KDIR=DIR   对着另一份内核构建树编译模块，默认是正在运行的内核的
#
# 设备的规范 kv_abi.h 在仓库的 include/virtio/ 里，也可以和这些源文件放在同一目录

obj-m := virtio_kv.o
ccflags-y := -I$(src) $(if $(wildcard $(src)/kv_abi.h),,-I$(src)/../../../include/virtio)

KDIR ?= /lib/modules/$(shell uname -r)/build
PROGRAMS := kvctl kvcheck

all: modules programs

modules:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

programs: $(PROGRAMS)

$(PROGRAMS): %: %.c kv_ioctl.h
	$(CC) -O2 -Wall -Wextra -static -pthread -I. -I../../../include/virtio -o $@ $<

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
	rm -f $(PROGRAMS)

.PHONY: all modules programs clean
