# rng.sh — 熵源

# 64 字节一块地读。同一段内容出现两次，说明驱动把没有写过的缓冲区交了出来
samples() {
    dd if=/dev/hwrng bs=64 count="$1" 2>/run/rng.err | od -An -v -tx1 -w16 > /run/rng
    [ -z "$(sort /run/rng | uniq -d)" ] || return 1
    [ "$(wc -l < /run/rng)" = $(($1 * 4)) ] || return 3
}

load_start() {
    rm -f /run/load.stop
    start_load sh -c 'while [ ! -e /run/load.stop ]; do
                          dd if=/dev/hwrng bs=64 count=4 2>/dev/null && : > /run/load.ready
                      done | od -An -v -tx1 -w16 | sort | uniq -d | grep -q . && exit 1; exit 0'
}

load_stop() {
    touch /run/load.stop
    wait_load
}

check() { samples 50; }
