/* tools/guest/kv/kvctl.c — 在 guest 里读写 virtio-kv 设备的表
 *
 * 一次运行对应一个请求（list 是一串 NEXT），输出和退出码直接反映设备的回答。
 */
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "kv_ioctl.h"

enum { EXIT_OK = 0, EXIT_STATUS = 1, EXIT_USAGE = 2, EXIT_NO_ANSWER = 3 };

static int g_fd;
static bool g_raw;
static struct kv_info g_info;

static void usage(FILE *f)
{
	fprintf(f,
"usage: kvctl [-d DEV] [-r] [-i VERSION] COMMAND\n"
"\n"
"  info               print limits, capacity and negotiated features\n"
"  get KEY            print the version and the value\n"
"  set KEY VALUE      write a value; VALUE '-' reads it from stdin\n"
"  del KEY            remove a key\n"
"  list               print every key with its version, in byte order\n"
"  wait KEY [VERSION] sleep until the version of KEY differs from VERSION\n"
"                     (default 0, a missing key), then print like get\n"
"\n"
"  -d DEV      character device (default /dev/kv0)\n"
"  -r          get, wait: write only the value, byte for byte\n"
"  -i VERSION  set, del: only if the key still has this version (0: missing)\n"
"\n"
"EXAMPLE:\n"
"  kvctl set color red\n"
"  kvctl -i 1 set color blue\n"
"  kvctl wait color 2\n"
"\n"
"EXIT: 0 done; 1 the device refused, its status is on stderr; 2 usage error;\n"
"3 the request got no answer, the errno is on stderr\n");
}

static uint64_t parse_version(const char *s)
{
	char *end;
	uint64_t v;

	errno = 0;
	v = strtoull(s, &end, 10);
	if (errno || end == s || *end || *s == '-') {
		fprintf(stderr, "kvctl: '%s' is not a version, expected a decimal number\n", s);
		exit(EXIT_USAGE);
	}
	return v;
}

static const char *status_name(uint32_t status)
{
	static const char *const names[] = {
		[VIRTIO_KV_S_OK] = "OK", [VIRTIO_KV_S_NOENT] = "NOENT",
		[VIRTIO_KV_S_MISMATCH] = "MISMATCH", [VIRTIO_KV_S_NOSPC] = "NOSPC",
		[VIRTIO_KV_S_TOOSMALL] = "TOOSMALL", [VIRTIO_KV_S_INVAL] = "INVAL",
		[VIRTIO_KV_S_UNSUPP] = "UNSUPP", [VIRTIO_KV_S_CANCELED] = "CANCELED",
	};

	return status < sizeof(names) / sizeof(names[0]) ? names[status] : "unknown";
}

/* 一个请求。没有得到回答时直接退出 */
static void request(struct kv_xfer *x)
{
	if (!ioctl(g_fd, KV_IOC_XFER, x))
		return;
	fprintf(stderr, "kvctl: no answer: %s\n", strerror(errno));
	exit(EXIT_NO_ANSWER);
}

static int refused(const struct kv_xfer *x)
{
	fprintf(stderr, "kvctl: %s", status_name(x->status));
	if (x->status == VIRTIO_KV_S_MISMATCH)
		fprintf(stderr, " version=%llu", (unsigned long long)x->version);
	fputc('\n', stderr);
	return EXIT_STATUS;
}

static void *xmalloc(size_t n)
{
	void *p = malloc(n ? n : 1);

	if (!p) {
		fprintf(stderr, "kvctl: out of memory\n");
		exit(EXIT_NO_ANSWER);
	}
	return p;
}

/* get 和 wait：buffer 按设备的上限给，不会 TOOSMALL */
static int cmd_read(uint16_t type, const char *key, uint64_t version)
{
	char *value = xmalloc(g_info.max_value_len);
	struct kv_xfer x = {
		.type = type, .key = (uintptr_t)key, .key_len = strlen(key),
		.value = (uintptr_t)value, .value_len = g_info.max_value_len, .version = version,
	};

	request(&x);
	if (x.status != VIRTIO_KV_S_OK)
		return refused(&x);
	if (!g_raw)
		printf("version=%llu value=", (unsigned long long)x.version);
	fwrite(value, 1, x.value_len, stdout);
	if (!g_raw)
		putchar('\n');
	free(value);
	return EXIT_OK;
}

static int cmd_write(uint16_t type, const char *key, const char *value, size_t len,
		     const char *if_version)
{
	struct kv_xfer x = {
		.type = type, .key = (uintptr_t)key, .key_len = strlen(key),
		.value = (uintptr_t)value, .value_len = len,
		.flags = if_version ? VIRTIO_KV_REQ_F_IF_VERSION : 0,
		.version = if_version ? parse_version(if_version) : 0,
	};

	request(&x);
	if (x.status != VIRTIO_KV_S_OK)
		return refused(&x);
	if (type == VIRTIO_KV_T_SET)
		printf("version=%llu\n", (unsigned long long)x.version);
	return EXIT_OK;
}

static int cmd_set(const char *key, const char *value, const char *if_version)
{
	size_t len = 0, room = (size_t)g_info.max_value_len + 1;
	ssize_t n;
	char *buf;

	if (strcmp(value, "-"))
		return cmd_write(VIRTIO_KV_T_SET, key, value, strlen(value), if_version);
	/* 多读一个字节：超过上限的值由驱动拒绝，而不是在这里悄悄截断 */
	buf = xmalloc(room);
	while (len < room && (n = read(STDIN_FILENO, buf + len, room - len)) != 0) {
		if (n < 0) {
			perror("kvctl: stdin");
			return EXIT_USAGE;
		}
		len += n;
	}
	return cmd_write(VIRTIO_KV_T_SET, key, buf, len, if_version);
}

static int cmd_list(void)
{
	char *prev = xmalloc(g_info.max_key_len), *next = xmalloc(g_info.max_key_len), *tmp;
	uint32_t len = 0;

	for (;;) {
		struct kv_xfer x = {
			.type = VIRTIO_KV_T_NEXT, .key = (uintptr_t)prev, .key_len = len,
			.value = (uintptr_t)next, .value_len = g_info.max_key_len,
		};

		request(&x);
		if (x.status == VIRTIO_KV_S_NOENT)
			return EXIT_OK;
		if (x.status != VIRTIO_KV_S_OK)
			return refused(&x);
		printf("%.*s version=%llu\n", (int)x.value_len, next, (unsigned long long)x.version);
		tmp = prev;
		prev = next;
		next = tmp;
		len = x.value_len;
	}
}

static int cmd_info(void)
{
	printf("max-key=%u max-value=%u capacity=%llu wait=%s cas=%s\n", g_info.max_key_len,
	       g_info.max_value_len, (unsigned long long)g_info.capacity,
	       g_info.features & (1ull << VIRTIO_KV_F_WAIT) ? "on" : "off",
	       g_info.features & (1ull << VIRTIO_KV_F_CAS) ? "on" : "off");
	return EXIT_OK;
}

static int run(int argc, char **argv, const char *if_version)
{
	const char *cmd = argv[0];

	if (!strcmp(cmd, "info") && argc == 1)
		return cmd_info();
	if (!strcmp(cmd, "list") && argc == 1)
		return cmd_list();
	if (!strcmp(cmd, "get") && argc == 2)
		return cmd_read(VIRTIO_KV_T_GET, argv[1], 0);
	if (!strcmp(cmd, "wait") && (argc == 2 || argc == 3))
		return cmd_read(VIRTIO_KV_T_WAIT, argv[1], argc == 3 ? parse_version(argv[2]) : 0);
	if (!strcmp(cmd, "set") && argc == 3)
		return cmd_set(argv[1], argv[2], if_version);
	if (!strcmp(cmd, "del") && argc == 2)
		return cmd_write(VIRTIO_KV_T_DEL, argv[1], NULL, 0, if_version);
	fprintf(stderr, "kvctl: unknown command '%s' or wrong number of arguments\n\n", cmd);
	usage(stderr);
	return EXIT_USAGE;
}

/* 有处理函数的信号会打断等待，这样 wait 能报告自己被打断 */
static void on_signal(int sig)
{
	(void)sig;
}

int main(int argc, char **argv)
{
	const struct sigaction sa = { .sa_handler = on_signal };
	const char *dev = "/dev/kv0", *if_version = NULL;
	int c, r;

	while ((c = getopt(argc, argv, "+d:ri:h")) != -1) {
		switch (c) {
		case 'd': dev = optarg; break;
		case 'r': g_raw = true; break;
		case 'i': if_version = optarg; break;
		case 'h': usage(stdout); return EXIT_OK;
		default:  usage(stderr); return EXIT_USAGE;
		}
	}
	if (optind == argc) {
		usage(stderr);
		return EXIT_USAGE;
	}
	g_fd = open(dev, O_RDWR | O_CLOEXEC);
	if (g_fd < 0 || ioctl(g_fd, KV_IOC_INFO, &g_info)) {
		fprintf(stderr, "kvctl: %s: %s\n", dev, strerror(errno));
		return EXIT_NO_ANSWER;
	}
	sigaction(SIGUSR1, &sa, NULL);
	r = run(argc - optind, argv + optind, if_version);
	if (fflush(stdout)) {
		perror("kvctl: stdout");
		return EXIT_NO_ANSWER;
	}
	return r;
}
