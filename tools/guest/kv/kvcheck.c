/* kvcheck — 许多线程同时使用 virtio-kv 设备，核对每个回答
 *
 *   kvcheck load [DEV]      一直做，直到收到 SIGTERM
 *   kvcheck verify [DEV]    每个线程做完固定的轮数就结束
 *
 * 各个线程和它们的判据：
 *   counter  用 IF_VERSION 给同一个数加一。最后的值必须等于成功的次数：一次写入丢了或者做了两
 *            遍都会对不上
 *   data     写、读、删自己的键，长度任意。读到的必须是最后写的
 *   list     用 NEXT 遍历。键严格递增，data 和 counter 以外一直都在的键一个不少
 *   ping/pong  靠 WAIT 轮流写两个键。漏掉一次唤醒就从此停住，所以第一对从不打断；第二对不停地
 *            被信号打断，检查取消
 *
 * 设备可能随时被拿走再还回来，这时重新打开它接着做。没有得到回答的写入可能已经执行，也可能没
 * 有，判据里两种都算对。
 *
 * 退出码：0 都对，1 内容错误，2 用法错误，3 没有错误内容，但没有做完，或者一轮都没做成
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "kv_ioctl.h"

#define COUNTERS       3u
#define WRITERS        3u
#define PAIRS          2u
#define STABLE         20u          /* 一直都在的键 */
#define VERIFY_ROUNDS  200u
#define VERIFY_SECONDS 25           /* 只兜底设备不再工作 */
#define MAX_VALUE      4096u

struct client {
	int      fd;
	unsigned seed;
};

struct answer {
	uint32_t status, len;
	uint64_t version;
	bool     known;             /* false：没有得到回答 */
};

static const char *g_dev = "/dev/kv0";
static bool g_verify;
static time_t g_deadline;
static volatile sig_atomic_t g_stop;
static atomic_bool g_bad, g_late;
static atomic_uint g_rounds, g_added, g_unsure, g_interrupted;

static void on_term(int sig) { (void)sig; g_stop = 1; }
static void on_poke(int sig) { (void)sig; }

static void bad(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	printf("kvcheck: ");
	vprintf(fmt, ap);
	putchar('\n');
	va_end(ap);
	g_bad = true;
}

static bool gave_up(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	if (g_verify && now.tv_sec > g_deadline)
		g_late = true;
	return g_bad || g_late;
}

static bool more(unsigned round)
{
	return !gave_up() && !g_stop && (!g_verify || round < VERIFY_ROUNDS);
}

/* 设备没了。节点什么时候回来没有能等的信号 */
static void reopen(struct client *c)
{
	if (c->fd >= 0)
		close(c->fd);
	while ((c->fd = open(g_dev, O_RDWR)) < 0 && !gave_up() && !g_stop)
		usleep(1000);
}

/* 一个请求。known 为 false 时设备已经重新打开过，或者该停了 */
static struct answer ask(struct client *c, uint16_t type, const char *key, const void *in,
			 uint32_t in_len, void *out, uint32_t room, const uint64_t *if_version)
{
	const bool set = type == VIRTIO_KV_T_SET;
	struct kv_xfer x = {
		.type = type, .key = (uintptr_t)key, .key_len = strlen(key),
		.value = (uintptr_t)(set ? in : out), .value_len = set ? in_len : room,
		.version = if_version ? *if_version : 0,
		.flags = if_version && type != VIRTIO_KV_T_WAIT ? VIRTIO_KV_REQ_F_IF_VERSION : 0,
	};

	if (!ioctl(c->fd, KV_IOC_XFER, &x)) {
		if (x.status == VIRTIO_KV_S_INVAL || x.status == VIRTIO_KV_S_UNSUPP ||
		    x.status == VIRTIO_KV_S_TOOSMALL || x.status == VIRTIO_KV_S_NOSPC ||
		    x.status == VIRTIO_KV_S_CANCELED)
			bad("request %u for '%s' ended with status %u", type, key, x.status);
		return (struct answer){ x.status, x.value_len, x.version, true };
	}
	if (errno == EINTR && type == VIRTIO_KV_T_WAIT)
		g_interrupted++;
	else if (errno == ENODEV || errno == EBADF)
		reopen(c);
	else
		bad("request %u for '%s': %s", type, key, strerror(errno));
	return (struct answer){ .known = false };
}

/* 写到有回答为止，写两遍也没有关系的内容才能用它 */
static struct answer put(struct client *c, const char *key, const void *value, uint32_t len)
{
	struct answer a;

	do
		a = ask(c, VIRTIO_KV_T_SET, key, value, len, NULL, 0, NULL);
	while (!a.known && !gave_up() && c->fd >= 0);
	return a;
}

/* 键里存着一个十进制数，没有这个键时是 0 */
static struct answer number(struct client *c, uint16_t type, const char *key, uint64_t version,
			    unsigned long *n)
{
	char text[32] = "";
	struct answer a = ask(c, type, key, NULL, 0, text, sizeof(text) - 1,
			      type == VIRTIO_KV_T_WAIT ? &version : NULL);

	*n = strtoul(text, NULL, 10);
	return a;
}

static void done_one(void)
{
	if (!g_rounds++ && !g_verify)
		close(creat("/run/load.ready", 0600));
}

/* ------------------------------------------------------------------ */

static void *counter(void *arg)
{
	struct client *c = arg;
	unsigned round;

	for (round = 0; more(round); round++) {
		unsigned long n;
		char text[32];
		struct answer a = number(c, VIRTIO_KV_T_GET, "counter", 0, &n);

		if (!a.known)
			continue;
		snprintf(text, sizeof(text), "%lu", n + 1);
		a = ask(c, VIRTIO_KV_T_SET, "counter", text, strlen(text), NULL, 0, &a.version);
		if (!a.known)
			g_unsure++;
		else if (a.status == VIRTIO_KV_S_OK)
			g_added++;
		else if (a.status != VIRTIO_KV_S_MISMATCH)
			bad("adding one to the counter: status %u", a.status);
		done_one();
	}
	return NULL;
}

static void fill(uint32_t *buf, uint32_t len, uint32_t tag)
{
	uint32_t i;

	for (i = 0; i < len / 4; i++)
		buf[i] = tag * 0x9e3779b1u + i;
}

static void *writer(void *arg)
{
	struct client *c = arg;
	static atomic_uint ids;
	uint32_t want[MAX_VALUE / 4], got[MAX_VALUE / 4];
	uint64_t version = 0;
	unsigned round;
	char key[16];

	/* 排在固定的键中间，增删时那些键的位置跟着移动 */
	snprintf(key, sizeof(key), "s%02u-data", 3 + 5 * ids++);
	for (round = 0; more(round); round++) {
		uint32_t len = rand_r(&c->seed) % (round % 4 ? 64 : MAX_VALUE / 4 + 1) * 4;
		struct answer a;

		fill(want, len, rand_r(&c->seed));
		a = put(c, key, want, len);
		if (!a.known)
			break;
		if (a.version <= version)
			bad("%s: version %llu after %llu", key, (unsigned long long)a.version,
			    (unsigned long long)version);
		version = a.version;
		a = ask(c, VIRTIO_KV_T_GET, key, NULL, 0, got, sizeof(got), NULL);
		if (a.known && (a.status || a.len != len || a.version != version ||
				memcmp(want, got, len)))
			bad("%s: wrote %u bytes as version %llu, read status %u, %u bytes, version %llu, "
			    "content %s", key, len, (unsigned long long)version, a.status, a.len,
			    (unsigned long long)a.version, memcmp(want, got, len) ? "differs" : "equal");
		if (rand_r(&c->seed) % 3 == 0) {
			a = ask(c, VIRTIO_KV_T_DEL, key, NULL, 0, NULL, 0, NULL);
			if (a.known && a.status)
				bad("%s: deleting it: status %u", key, a.status);
		}
		done_one();
	}
	return NULL;
}

static void *lister(void *arg)
{
	struct client *c = arg;
	unsigned round;

	for (round = 0; more(round); round++) {
		char key[300] = "", next[300];
		unsigned stable = 0;

		for (;;) {
			struct answer a = ask(c, VIRTIO_KV_T_NEXT, key, NULL, 0, next, 256, NULL);

			/* 上一个键还在手里，设备回来之后接着问 */
			if (!a.known && !gave_up() && !g_stop)
				continue;
			if (!a.known || a.status)
				break;
			next[a.len] = '\0';
			if (strcmp(next, key) <= 0)
				bad("'%s' came after '%s'", next, key);
			stable += strlen(next) == 3 && next[0] == 's';
			strcpy(key, next);
			if (gave_up())
				break;
		}
		if (!gave_up() && !g_stop && stable != STABLE)
			bad("the listing has %u of %u keys", stable, STABLE);
		done_one();
	}
	return NULL;
}

/* 等到 key 里的数不小于 n */
static bool wait_number(struct client *c, const char *key, unsigned long n, unsigned long *got)
{
	uint64_t version = 0;

	for (;;) {
		struct answer a = number(c, VIRTIO_KV_T_WAIT, key, version, got);

		if (gave_up() || c->fd < 0)
			return false;
		if (!a.known)
			continue;
		if (a.version == version)
			bad("waiting for '%s' to change ended with the version it had", key);
		if (*got >= n)
			return true;
		version = a.version;
	}
}

#define LAST 1000000000ul		/* 对方该结束了 */

struct pair { struct client c[2]; char ping[16], pong[16]; };

static void put_number(struct client *c, const char *key, unsigned long n)
{
	char text[32];

	snprintf(text, sizeof(text), "%lu", n);
	put(c, key, text, strlen(text));
}

static void *ping(void *arg)
{
	struct pair *p = arg;
	unsigned long n, got;

	for (n = 1; more(n - 1); n++) {
		put_number(&p->c[0], p->ping, n);
		if (!wait_number(&p->c[0], p->pong, n, &got))
			break;
		if (got != n)
			bad("%s is %lu, expected %lu", p->pong, got, n);
		done_one();
	}
	put_number(&p->c[0], p->ping, LAST);
	return NULL;
}

static void *pong(void *arg)
{
	struct pair *p = arg;
	unsigned long n, got;

	for (n = 1; wait_number(&p->c[1], p->ping, n, &got) && got != LAST; n++) {
		if (got != n)
			bad("%s is %lu, expected %lu", p->ping, got, n);
		put_number(&p->c[1], p->pong, n);
	}
	return NULL;
}

/* ------------------------------------------------------------------ */

struct thread { pthread_t t; struct client c; bool poked, done; };

static void start(struct thread *t, void *(*fn)(void *), void *arg)
{
	if (pthread_create(&t->t, NULL, fn, arg)) {
		perror("kvcheck: pthread_create");
		exit(2);
	}
}

/* 等全部线程结束，其间打断该打断的。出错之后，等不到对方的线程也要靠打断才能停 */
static void join(struct thread *t, unsigned n)
{
	unsigned i, left = n, turn = 0;

	while (left) {
		usleep(700);
		turn++;
		for (i = 0; i < n; i++) {
			if (t[i].done)
				continue;
			if (!pthread_tryjoin_np(t[i].t, NULL)) {
				t[i].done = true;
				left--;
			} else if (gave_up() || (t[i].poked && turn % (3 + i % 3) == 0)) {
				pthread_kill(t[i].t, SIGUSR1);
			}
		}
	}
}

static void prepare(struct client *c, struct pair *p, unsigned long *base)
{
	unsigned i;
	char key[16];

	for (i = 0; i < STABLE; i++) {
		snprintf(key, sizeof(key), "s%02u", i);
		put(c, key, "stable", 6);
	}
	for (i = 0; i < PAIRS; i++) {
		snprintf(p[i].ping, sizeof(p[i].ping), "ping%u", i);
		snprintf(p[i].pong, sizeof(p[i].pong), "pong%u", i);
		put_number(c, p[i].ping, 0);
		put_number(c, p[i].pong, 0);
	}
	while (!number(c, VIRTIO_KV_T_GET, "counter", 0, base).known && !gave_up() && !g_stop)
		;
}

int main(int argc, char **argv)
{
	const struct sigaction term = { .sa_handler = on_term }, poke = { .sa_handler = on_poke };
	struct thread t[COUNTERS + WRITERS + 1 + 2 * PAIRS] = { 0 };
	struct client c = { .fd = -1, .seed = 1 };
	struct pair pairs[PAIRS] = { 0 };
	unsigned long base, final;
	unsigned i, n = 0;
	struct timespec now;

	if (argc < 2 || argc > 3 || (strcmp(argv[1], "load") && strcmp(argv[1], "verify"))) {
		fprintf(stderr, "usage: kvcheck load|verify [DEV]\n");
		return 2;
	}
	g_verify = !strcmp(argv[1], "verify");
	if (argc == 3)
		g_dev = argv[2];
	clock_gettime(CLOCK_MONOTONIC, &now);
	g_deadline = now.tv_sec + VERIFY_SECONDS;
	sigaction(SIGTERM, &term, NULL);
	sigaction(SIGUSR1, &poke, NULL);

	reopen(&c);
	prepare(&c, pairs, &base);
	for (i = 0; i < sizeof(t) / sizeof(t[0]); i++)
		t[i].c = (struct client){ .fd = open(g_dev, O_RDWR), .seed = i + 1 };
	for (i = 0; i < COUNTERS; i++, n++)
		start(&t[n], counter, &t[n].c);
	for (i = 0; i < WRITERS; i++, n++)
		start(&t[n], writer, &t[n].c);
	start(&t[n], lister, &t[n].c);
	n++;
	for (i = 0; i < PAIRS; i++, n += 2) {
		pairs[i].c[0] = t[n].c;
		pairs[i].c[1] = t[n + 1].c;
		t[n].poked = t[n + 1].poked = i > 0;
		start(&t[n], ping, &pairs[i]);
		start(&t[n + 1], pong, &pairs[i]);
	}
	join(t, n);

	g_stop = 0;                     /* 最后一次读还要用到设备 */
	if (!g_bad) {
		while (!number(&c, VIRTIO_KV_T_GET, "counter", 0, &final).known && !gave_up())
			;
		if (!gave_up() && (final < base + g_added || final > base + g_added + g_unsure))
			bad("the counter went from %lu to %lu, %u additions succeeded, %u had no answer",
			    base, final, g_added, g_unsure);
	}
	printf("kvcheck: %u rounds, %u additions, %u without an answer, %u waits interrupted\n",
	       g_rounds, g_added, g_unsure, g_interrupted);
	return g_bad ? 1 : g_late || !g_rounds ? 3 : 0;
}
