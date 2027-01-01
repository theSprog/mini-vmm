#!/usr/bin/env bash
# tests/offline/initramfs.sh — build_initramfs.sh --add-program：host 的动态链接程序在只有 busybox 的根文件系统里能运行
#
# 解开打好的包，chroot 进去执行，所以缺任何一个库都会失败，不需要启动 guest。
#
# 用法：./tests/offline/initramfs.sh

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"

auto_tests() {
head1 "build_initramfs.sh --add-program"

if ! unshare -r true 2>/dev/null || ! command -v busybox >/dev/null || ! command -v bsdtar >/dev/null; then
    skip_case "--add-program" "needs unprivileged user namespaces, a static busybox and bsdtar"
    return
fi

W="$(mktemp -d)"
trap 'rm -rf -- "$W"' EXIT
mkdir -p "$W/bin" "$W/root"
# pthread_exit 让 glibc 载入 libgcc_s.so.1，ldd 列不出这个库。程序故意和 busybox 的一个
# applet 同名：那个位置原来是指向 busybox 的链接，不能顺着它写
cat > "$W/wget.c" <<'EOF'
#include <pthread.h>
#include <stdio.h>
static void *run(void *arg) { pthread_exit(arg); }
int main(void)
{
    pthread_t t;
    void *ret = NULL;
    if (pthread_create(&t, NULL, run, "thread finished") || pthread_join(t, &ret))
        return 1;
    return puts(ret) < 0;
}
EOF
"${CC:-cc}" -o "$W/bin/wget" "$W/wget.c" -pthread

run_case "a program from PATH is packed" \
    env PATH="$W/bin:$PATH" "$ROOT/tools/build_initramfs.sh" "$W/out.cpio.gz" --add-program wget
expect_rc 0
end_case
bsdtar -xf "$W/out.cpio.gz" -C "$W/root" --exclude ./dev/console 2>/dev/null

run_case "it runs in the image, a thread exits" unshare -r chroot "$W/root" /bin/wget
expect_rc 0
expect_has "thread finished"
end_case

run_case "busybox is still busybox" unshare -r chroot "$W/root" /bin/busybox echo intact
expect_rc 0
expect_has "intact"
end_case

run_case "a program that does not exist is refused" \
    "$ROOT/tools/build_initramfs.sh" "$W/none.cpio.gz" --add-program no-such-program
expect_rc 1
expect_has "--add-program: no-such-program not found"
end_case
}

offline_main "$@"
