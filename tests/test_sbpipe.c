#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define DEV0 "/dev/sbpipe0"
#define DEV1 "/dev/sbpipe1"
#define ATOMIC_MAX 64
#define FRAME_MAGIC 0x53425031U /* "SBP1" */
#define NUM_WRITERS 4
#define NUM_READERS 4

static size_t g_capacity = 4096;
static int g_stress_sec = 60;
static int g_pass = 0;
static int g_fail = 0;

static double now_sec(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void drain_device(const char *path)
{
	int fd = open(path, O_RDONLY | O_NONBLOCK);
	if (fd < 0)
		return;
	char tmp[512];
	while (read(fd, tmp, sizeof(tmp)) > 0)
		;
	close(fd);
}

static int run_tc(const char *id, const char *desc, int (*fn)(void))
{
	drain_device(DEV0);
	drain_device(DEV1);
	printf("[RUN ] %s: %s\n", id, desc);
	fflush(stdout);
	int rc = fn();
	if (rc == 0) {
		printf("[PASS] %s\n", id);
		g_pass++;
	} else {
		printf("[FAIL] %s (rc=%d)\n", id, rc);
		g_fail++;
	}
	fflush(stdout);
	return rc;
}

/* TC01: Kiem tra 2 thiet bi /dev/sbpipe0 va /dev/sbpipe1 */
static int tc01_device_nodes(void)
{
	struct stat s0, s1;
	if (stat(DEV0, &s0) != 0 || stat(DEV1, &s1) != 0) {
		perror("  stat");
		return 1;
	}
	if (!S_ISCHR(s0.st_mode) || !S_ISCHR(s1.st_mode))
		return 2;
	if (major(s0.st_rdev) != major(s1.st_rdev))
		return 3;
	if (minor(s0.st_rdev) != 0 || minor(s1.st_rdev) != 1)
		return 4;
	return 0;
}

/* TC02: Doc lap trang thai giua 2 thiet bi & kiem tra capacity */
static int tc02_isolation_and_capacity(void)
{
	int fd0 = open(DEV0, O_RDWR | O_NONBLOCK);
	int fd1 = open(DEV1, O_RDWR | O_NONBLOCK);
	if (fd0 < 0 || fd1 < 0)
		return 1;

	const char *m0 = "DATA_PIPE_0";
	const char *m1 = "DATA_PIPE_1_EXTRA";
	char buf[64];

	if (write(fd0, m0, strlen(m0)) != (ssize_t)strlen(m0))
		goto fail;
	if (write(fd1, m1, strlen(m1)) != (ssize_t)strlen(m1))
		goto fail;

	ssize_t n1 = read(fd1, buf, sizeof(buf));
	if (n1 != (ssize_t)strlen(m1) || memcmp(buf, m1, strlen(m1)) != 0)
		goto fail;
	ssize_t n0 = read(fd0, buf, sizeof(buf));
	if (n0 != (ssize_t)strlen(m0) || memcmp(buf, m0, strlen(m0)) != 0)
		goto fail;

	/* Kiem tra dung dung luong capacity tren fd0 */
	char *fill = malloc(g_capacity);
	if (!fill)
		goto fail;
	memset(fill, 'X', g_capacity);
	ssize_t w = write(fd0, fill, g_capacity);
	free(fill);
	if (w != (ssize_t)g_capacity)
		goto fail;

	/* Ghi them 1 byte khi day phai EAGAIN, nhung fd1 van ghi binh thuong */
	char c = 'Z';
	if (write(fd0, &c, 1) != -1 || errno != EAGAIN)
		goto fail;
	if (write(fd1, &c, 1) != 1)
		goto fail;

	close(fd0);
	close(fd1);
	return 0;
fail:
	close(fd0);
	close(fd1);
	return 2;
}

/* TC03: Stream device - lseek() tra ve ESPIPE */
static int tc03_stream_lseek(void)
{
	int fd = open(DEV0, O_RDWR);
	if (fd < 0)
		return 1;

	int whence[3] = { SEEK_SET, SEEK_CUR, SEEK_END };
	for (int i = 0; i < 3; i++) {
		errno = 0;
		off_t pos = lseek(fd, 0, whence[i]);
		if (pos != (off_t)-1 || errno != ESPIPE) {
			fprintf(stderr, "  lseek(whence=%d) returned %ld errno=%d\n",
				whence[i], (long)pos, errno);
			close(fd);
			return 2;
		}
	}
	close(fd);
	return 0;
}

/* TC04: read() FIFO, toi da so byte yeu cau, xoa khoi buffer */
static int tc04_read_fifo(void)
{
	int fd = open(DEV0, O_RDWR | O_NONBLOCK);
	if (fd < 0)
		return 1;

	if (write(fd, "ABCDE", 5) != 5 || write(fd, "FGHIJ", 5) != 5)
		goto fail;

	char buf[16];
	if (read(fd, buf, 3) != 3 || memcmp(buf, "ABC", 3) != 0)
		goto fail;
	if (read(fd, buf, 4) != 4 || memcmp(buf, "DEFG", 4) != 0)
		goto fail;
	if (read(fd, buf, 10) != 3 || memcmp(buf, "HIJ", 3) != 0)
		goto fail;
	if (read(fd, buf, 1) != -1 || errno != EAGAIN)
		goto fail;

	close(fd);
	return 0;
fail:
	close(fd);
	return 2;
}

/* TC05: read() ngu khi buffer rong va con writer */
static void *tc05_writer_fn(void *arg)
{
	int fd = *(int *)arg;
	usleep(200000); /* 200 ms */
	(void)write(fd, "WAKEUP", 6);
	return NULL;
}

static int tc05_read_blocking(void)
{
	int rfd = open(DEV0, O_RDONLY);
	int wfd = open(DEV0, O_WRONLY);
	if (rfd < 0 || wfd < 0)
		return 1;

	pthread_t th;
	pthread_create(&th, NULL, tc05_writer_fn, &wfd);

	char buf[16];
	double t0 = now_sec();
	ssize_t n = read(rfd, buf, sizeof(buf));
	double dt = now_sec() - t0;

	pthread_join(th, NULL);
	close(rfd);
	close(wfd);

	if (n != 6 || memcmp(buf, "WAKEUP", 6) != 0 || dt < 0.15) {
		fprintf(stderr, "  n=%zd dt=%.3f\n", n, dt);
		return 2;
	}
	return 0;
}

/* TC06: read() tra ve 0 (EOF) khi rong va khong con writer */
static void *tc06_closer_fn(void *arg)
{
	int fd = *(int *)arg;
	usleep(150000);
	close(fd);
	return NULL;
}

static int tc06_read_eof(void)
{
	/* Phan A: khong co writer nao mo san */
	int rfd = open(DEV0, O_RDONLY);
	if (rfd < 0)
		return 1;
	char buf[16];
	if (read(rfd, buf, sizeof(buf)) != 0) {
		close(rfd);
		return 2;
	}

	/* Phan B: reader dang ngu thi writer cuoi cung dong */
	int wfd = open(DEV0, O_WRONLY);
	if (wfd < 0) {
		close(rfd);
		return 3;
	}
	pthread_t th;
	pthread_create(&th, NULL, tc06_closer_fn, &wfd);

	double t0 = now_sec();
	ssize_t n = read(rfd, buf, sizeof(buf));
	double dt = now_sec() - t0;

	pthread_join(th, NULL);
	close(rfd);

	if (n != 0 || dt < 0.10) {
		fprintf(stderr, "  EOF wakeup failed: n=%zd dt=%.3f\n", n, dt);
		return 4;
	}
	return 0;
}

/* TC07: write() con cho trong (>64 byte) ghi nhieu nhat co the */
static int tc07_write_partial_large(void)
{
	int fd = open(DEV0, O_RDWR | O_NONBLOCK);
	if (fd < 0)
		return 1;

	size_t prefill = g_capacity - 100;
	char *tmp = malloc(g_capacity);
	if (!tmp) {
		close(fd);
		return 2;
	}
	memset(tmp, 'A', prefill);
	if (write(fd, tmp, prefill) != (ssize_t)prefill) {
		free(tmp);
		close(fd);
		return 3;
	}

	char big[256];
	memset(big, 'B', sizeof(big));
	ssize_t w = write(fd, big, sizeof(big));
	free(tmp);
	close(fd);

	if (w != 100) {
		fprintf(stderr, "  expected 100, got %zd\n", w);
		return 4;
	}
	return 0;
}

/* TC08: write() ngu khi buffer day cho den khi reader giai phong cho */
static void *tc08_reader_fn(void *arg)
{
	int fd = *(int *)arg;
	char buf[128];
	usleep(200000);
	(void)read(fd, buf, sizeof(buf));
	return NULL;
}

static int tc08_write_blocking(void)
{
	int fd = open(DEV0, O_RDWR);
	if (fd < 0)
		return 1;

	char *fill = malloc(g_capacity);
	if (!fill) {
		close(fd);
		return 2;
	}
	memset(fill, 'F', g_capacity);
	if (write(fd, fill, g_capacity) != (ssize_t)g_capacity) {
		free(fill);
		close(fd);
		return 3;
	}
	free(fill);

	pthread_t th;
	pthread_create(&th, NULL, tc08_reader_fn, &fd);

	char payload[64];
	memset(payload, 'W', sizeof(payload));
	double t0 = now_sec();
	ssize_t w = write(fd, payload, sizeof(payload));
	double dt = now_sec() - t0;

	pthread_join(th, NULL);
	close(fd);

	if (w != 64 || dt < 0.15) {
		fprintf(stderr, "  w=%zd dt=%.3f\n", w, dt);
		return 4;
	}
	return 0;
}

/* TC09: write() <= 64 byte nguyen tu, khong bao gio xen ke */
struct tc09_warg {
	int id;
	int count;
};

static void *tc09_writer_fn(void *arg)
{
	struct tc09_warg *a = (struct tc09_warg *)arg;
	int fd = open(DEV0, O_WRONLY);
	if (fd < 0)
		return (void *)1;

	unsigned char msg[ATOMIC_MAX];
	memset(msg, 'A' + a->id, sizeof(msg));

	for (int i = 0; i < a->count; i++) {
		ssize_t w = write(fd, msg, sizeof(msg));
		if (w != ATOMIC_MAX) {
			close(fd);
			return (void *)2;
		}
	}
	close(fd);
	return NULL;
}

static int tc09_write_atomic_64(void)
{
	/* Phan A: Chi con 32 byte trong -> write 64 byte O_NONBLOCK phai EAGAIN (khong ghi nua voi) */
	int fd = open(DEV0, O_RDWR | O_NONBLOCK);
	if (fd < 0)
		return 1;
	size_t pre = g_capacity - 32;
	char *buf = malloc(pre);
	if (!buf) {
		close(fd);
		return 2;
	}
	memset(buf, 'P', pre);
	if (write(fd, buf, pre) != (ssize_t)pre) {
		free(buf);
		close(fd);
		return 3;
	}
	free(buf);

	char pkt[ATOMIC_MAX];
	memset(pkt, 'Q', sizeof(pkt));
	errno = 0;
	if (write(fd, pkt, ATOMIC_MAX) != -1 || errno != EAGAIN) {
		fprintf(stderr, "  expected EAGAIN for 64B write with 32B free\n");
		close(fd);
		return 4;
	}
	close(fd);
	drain_device(DEV0);

	/* Phan B: 4 writer cung ghi 2000 goi 64 byte, 1 reader kiem tra khong xen ke */
	int rfd = open(DEV0, O_RDONLY);
	if (rfd < 0)
		return 5;

	pthread_t th[4];
	struct tc09_warg args[4];
	const int per_writer = 2000;
	for (int i = 0; i < 4; i++) {
		args[i].id = i;
		args[i].count = per_writer;
		pthread_create(&th[i], NULL, tc09_writer_fn, &args[i]);
	}

	int total_pkts = 0;
	int bad = 0;
	unsigned char rbuf[ATOMIC_MAX];
	while (total_pkts < 4 * per_writer) {
		ssize_t n = read(rfd, rbuf, ATOMIC_MAX);
		if (n != ATOMIC_MAX) {
			bad = 1;
			break;
		}
		unsigned char first = rbuf[0];
		for (int j = 1; j < ATOMIC_MAX; j++) {
			if (rbuf[j] != first) {
				bad = 2;
				break;
			}
		}
		if (bad)
			break;
		total_pkts++;
	}

	for (int i = 0; i < 4; i++) {
		void *res = NULL;
		pthread_join(th[i], &res);
		if (res != NULL)
			bad = 3;
	}
	close(rfd);
	return bad;
}

/* TC10: O_NONBLOCK tra ve EAGAIN */
static int tc10_nonblock(void)
{
	int fd = open(DEV0, O_RDWR | O_NONBLOCK);
	if (fd < 0)
		return 1;

	char c = 'x';
	errno = 0;
	if (read(fd, &c, 1) != -1 || errno != EAGAIN) {
		close(fd);
		return 2;
	}

	char *fill = malloc(g_capacity);
	if (!fill) {
		close(fd);
		return 3;
	}
	memset(fill, 'N', g_capacity);
	if (write(fd, fill, g_capacity) != (ssize_t)g_capacity) {
		free(fill);
		close(fd);
		return 4;
	}
	free(fill);

	errno = 0;
	if (write(fd, &c, 1) != -1 || errno != EAGAIN) {
		close(fd);
		return 5;
	}

	close(fd);
	return 0;
}

/* TC11: Signal ngat read()/write() dang ngu -> EINTR (-ERESTARTSYS) */
static volatile sig_atomic_t g_sig_caught = 0;

static void sigusr1_handler(int sig)
{
	(void)sig;
	g_sig_caught = 1;
}

static void *tc11_killer_fn(void *arg)
{
	pthread_t target = *(pthread_t *)arg;
	usleep(150000);
	pthread_kill(target, SIGUSR1);
	return NULL;
}

static int tc11_signal_interrupt(void)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = sigusr1_handler;
	sa.sa_flags = 0; /* QUAN TRONG: khong bat SA_RESTART de nhan EINTR */
	if (sigaction(SIGUSR1, &sa, NULL) != 0)
		return 1;

	int fd = open(DEV0, O_RDWR);
	if (fd < 0)
		return 2;

	pthread_t self = pthread_self();
	pthread_t killer;
	char buf[16];

	/* Phan A: ngat read() dang ngu */
	g_sig_caught = 0;
	pthread_create(&killer, NULL, tc11_killer_fn, &self);
	errno = 0;
	ssize_t r = read(fd, buf, sizeof(buf));
	int r_err = errno;
	pthread_join(killer, NULL);
	if (r != -1 || r_err != EINTR || !g_sig_caught) {
		fprintf(stderr, "  read signal: r=%zd errno=%d\n", r, r_err);
		close(fd);
		return 3;
	}

	/* Phan B: lam day buffer roi ngat write() dang ngu */
	char *fill = malloc(g_capacity);
	if (!fill) {
		close(fd);
		return 4;
	}
	memset(fill, 'S', g_capacity);
	if (write(fd, fill, g_capacity) != (ssize_t)g_capacity) {
		free(fill);
		close(fd);
		return 5;
	}
	free(fill);

	g_sig_caught = 0;
	pthread_create(&killer, NULL, tc11_killer_fn, &self);
	errno = 0;
	ssize_t w = write(fd, "Z", 1);
	int w_err = errno;
	pthread_join(killer, NULL);
	close(fd);

	if (w != -1 || w_err != EINTR || !g_sig_caught) {
		fprintf(stderr, "  write signal: w=%zd errno=%d\n", w, w_err);
		return 6;
	}
	return 0;
}

/* TC12: Con tro user khong hop le -> EFAULT va buffer khong thay doi */
static int tc12_efault_unchanged(void)
{
	int fd = open(DEV0, O_RDWR | O_NONBLOCK);
	if (fd < 0)
		return 1;

	const char *sentinel = "KEEP_ME_SAFE";
	size_t slen = strlen(sentinel);
	if (write(fd, sentinel, slen) != (ssize_t)slen) {
		close(fd);
		return 2;
	}

	void *bad_ptr = mmap(NULL, 4096, PROT_NONE,
			     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (bad_ptr == MAP_FAILED) {
		close(fd);
		return 3;
	}

	errno = 0;
	if (read(fd, bad_ptr, slen) != -1 || errno != EFAULT) {
		fprintf(stderr, "  read(bad_ptr) did not return EFAULT (errno=%d)\n", errno);
		munmap(bad_ptr, 4096);
		close(fd);
		return 4;
	}

	errno = 0;
	if (write(fd, bad_ptr, slen) != -1 || errno != EFAULT) {
		fprintf(stderr, "  write(bad_ptr) did not return EFAULT (errno=%d)\n", errno);
		munmap(bad_ptr, 4096);
		close(fd);
		return 5;
	}
	munmap(bad_ptr, 4096);

	/* Kiem tra buffer con nguyen ven */
	char check[32];
	ssize_t n = read(fd, check, sizeof(check));
	close(fd);
	if (n != (ssize_t)slen || memcmp(check, sentinel, slen) != 0)
		return 6;

	return 0;
}

/* TC13: poll() bao doc/ghi dung theo trang thai buffer */
static void *tc13_delayed_writer(void *arg)
{
	int fd = *(int *)arg;
	usleep(150000);
	(void)write(fd, "POLL", 4);
	return NULL;
}

static int tc13_poll(void)
{
	int fd = open(DEV0, O_RDWR | O_NONBLOCK);
	if (fd < 0)
		return 1;

	struct pollfd pfd = { .fd = fd, .events = POLLIN | POLLOUT };

	/* 1. Buffer rong (con writer): chi POLLOUT */
	if (poll(&pfd, 1, 50) <= 0)
		goto fail;
	if ((pfd.revents & POLLIN) || !(pfd.revents & POLLOUT))
		goto fail;

	/* 2. Buffer co du lieu, chua day: ca POLLIN va POLLOUT */
	if (write(fd, "HELLO", 5) != 5)
		goto fail;
	if (poll(&pfd, 1, 50) <= 0)
		goto fail;
	if (!(pfd.revents & POLLIN) || !(pfd.revents & POLLOUT))
		goto fail;

	/* 3. Buffer day: chi POLLIN, khong POLLOUT */
	char *rest = malloc(g_capacity - 5);
	if (!rest)
		goto fail;
	memset(rest, 'P', g_capacity - 5);
	if (write(fd, rest, g_capacity - 5) != (ssize_t)(g_capacity - 5)) {
		free(rest);
		goto fail;
	}
	free(rest);
	if (poll(&pfd, 1, 50) <= 0)
		goto fail;
	if (!(pfd.revents & POLLIN) || (pfd.revents & POLLOUT))
		goto fail;

	/* 4. Don sach buffer roi cho blocking poll(POLLIN) thuc day */
	close(fd);
	drain_device(DEV0);

	int rfd = open(DEV0, O_RDONLY);
	int wfd = open(DEV0, O_WRONLY);
	if (rfd < 0 || wfd < 0)
		return 2;

	pthread_t th;
	pthread_create(&th, NULL, tc13_delayed_writer, &wfd);

	pfd.fd = rfd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	double t0 = now_sec();
	int pr = poll(&pfd, 1, 2000);
	double dt = now_sec() - t0;

	pthread_join(th, NULL);
	close(rfd);
	close(wfd);

	if (pr != 1 || !(pfd.revents & POLLIN) || dt < 0.10)
		return 3;
	return 0;

fail:
	close(fd);
	return 4;
}

/* TC15: Stress test 4 luong ghi + 4 luong doc (>= 60s), tu kiem chung tung goi 64B */
struct __attribute__((packed)) stress_frame {
	uint32_t magic;
	uint32_t writer_id;
	uint64_t seq;
	uint8_t  payload[44];
	uint32_t checksum;
};

_Static_assert(sizeof(struct stress_frame) == ATOMIC_MAX, "frame must be 64 bytes");

static uint32_t frame_checksum(const struct stress_frame *f)
{
	const uint8_t *p = (const uint8_t *)f;
	uint32_t h = 2166136261U;
	for (size_t i = 0; i < sizeof(*f) - sizeof(f->checksum); i++) {
		h ^= p[i];
		h *= 16777619U;
	}
	return h;
}

struct writer_tracker {
	pthread_mutex_t mtx;
	uint64_t sent_count;
	uint64_t recv_count;
	uint64_t max_seq_seen;
	uint8_t *bitmap;
	size_t bitmap_bytes;
};

struct stress_ctx {
	pthread_barrier_t start_barrier;
	double end_time;
	struct writer_tracker trackers[NUM_WRITERS];
	pthread_mutex_t err_mtx;
	uint64_t err_corrupt;
	uint64_t err_dup;
	uint64_t err_short_io;
	uint64_t err_bad_id;
};

struct thread_arg {
	struct stress_ctx *ctx;
	int id;
};

static void *stress_writer_fn(void *arg)
{
	struct thread_arg *ta = (struct thread_arg *)arg;
	struct stress_ctx *ctx = ta->ctx;
	int wid = ta->id;

	int fd = open(DEV0, O_WRONLY);
	pthread_barrier_wait(&ctx->start_barrier);
	if (fd < 0)
		return (void *)1;

	uint64_t seq = 0;
	struct stress_frame f;
	while (now_sec() < ctx->end_time) {
		f.magic = FRAME_MAGIC;
		f.writer_id = (uint32_t)wid;
		f.seq = seq;
		uint8_t seed = (uint8_t)((wid * 31U) ^ (seq & 0xFFU));
		for (size_t i = 0; i < sizeof(f.payload); i++)
			f.payload[i] = (uint8_t)(seed + i);
		f.checksum = frame_checksum(&f);

		ssize_t w = write(fd, &f, sizeof(f));
		if (w != (ssize_t)sizeof(f)) {
			pthread_mutex_lock(&ctx->err_mtx);
			ctx->err_short_io++;
			pthread_mutex_unlock(&ctx->err_mtx);
			break;
		}
		seq++;
	}

	ctx->trackers[wid].sent_count = seq;
	close(fd);
	return NULL;
}

static void *stress_reader_fn(void *arg)
{
	struct thread_arg *ta = (struct thread_arg *)arg;
	struct stress_ctx *ctx = ta->ctx;

	int fd = open(DEV0, O_RDONLY);
	pthread_barrier_wait(&ctx->start_barrier);
	if (fd < 0)
		return (void *)1;

	struct stress_frame f;
	for (;;) {
		ssize_t r = read(fd, &f, sizeof(f));
		if (r == 0)
			break; /* EOF: tat ca writer da dong va buffer rong */
		if (r != (ssize_t)sizeof(f)) {
			pthread_mutex_lock(&ctx->err_mtx);
			ctx->err_short_io++;
			pthread_mutex_unlock(&ctx->err_mtx);
			if (r < 0)
				break;
			continue;
		}

		if (f.magic != FRAME_MAGIC || f.checksum != frame_checksum(&f)) {
			pthread_mutex_lock(&ctx->err_mtx);
			ctx->err_corrupt++;
			pthread_mutex_unlock(&ctx->err_mtx);
			continue;
		}

		if (f.writer_id >= NUM_WRITERS) {
			pthread_mutex_lock(&ctx->err_mtx);
			ctx->err_bad_id++;
			pthread_mutex_unlock(&ctx->err_mtx);
			continue;
		}

		uint8_t seed = (uint8_t)((f.writer_id * 31U) ^ (f.seq & 0xFFU));
		bool payload_ok = true;
		for (size_t i = 0; i < sizeof(f.payload); i++) {
			if (f.payload[i] != (uint8_t)(seed + i)) {
				payload_ok = false;
				break;
			}
		}
		if (!payload_ok) {
			pthread_mutex_lock(&ctx->err_mtx);
			ctx->err_corrupt++;
			pthread_mutex_unlock(&ctx->err_mtx);
			continue;
		}

		/* Danh dau seq trong bitset cua writer tuong ung */
		struct writer_tracker *wt = &ctx->trackers[f.writer_id];
		pthread_mutex_lock(&wt->mtx);
		size_t byte_idx = (size_t)(f.seq >> 3);
		uint8_t bit_mask = (uint8_t)(1U << (f.seq & 7U));
		if (byte_idx >= wt->bitmap_bytes) {
			size_t new_cap = wt->bitmap_bytes ? wt->bitmap_bytes * 2 : (1U << 20);
			while (new_cap <= byte_idx)
				new_cap *= 2;
			uint8_t *nb = realloc(wt->bitmap, new_cap);
			if (nb) {
				memset(nb + wt->bitmap_bytes, 0, new_cap - wt->bitmap_bytes);
				wt->bitmap = nb;
				wt->bitmap_bytes = new_cap;
			}
		}
		if (wt->bitmap && byte_idx < wt->bitmap_bytes) {
			if (wt->bitmap[byte_idx] & bit_mask) {
				pthread_mutex_lock(&ctx->err_mtx);
				ctx->err_dup++;
				pthread_mutex_unlock(&ctx->err_mtx);
			} else {
				wt->bitmap[byte_idx] |= bit_mask;
				wt->recv_count++;
				if (f.seq > wt->max_seq_seen)
					wt->max_seq_seen = f.seq;
			}
		}
		pthread_mutex_unlock(&wt->mtx);
	}

	close(fd);
	return NULL;
}

static int tc15_stress_mt(void)
{
	struct stress_ctx ctx;
	memset(&ctx, 0, sizeof(ctx));
	pthread_barrier_init(&ctx.start_barrier, NULL, NUM_WRITERS + NUM_READERS);
	pthread_mutex_init(&ctx.err_mtx, NULL);

	for (int i = 0; i < NUM_WRITERS; i++) {
		pthread_mutex_init(&ctx.trackers[i].mtx, NULL);
		ctx.trackers[i].bitmap_bytes = 1U << 20; /* 1 MiB (~8M frames/writer) */
		ctx.trackers[i].bitmap = calloc(1, ctx.trackers[i].bitmap_bytes);
	}

	ctx.end_time = now_sec() + (double)g_stress_sec;

	pthread_t wth[NUM_WRITERS], rth[NUM_READERS];
	struct thread_arg wargs[NUM_WRITERS], rargs[NUM_READERS];

	printf("  Running %dW x %dR stress test for %d seconds...\n",
	       NUM_WRITERS, NUM_READERS, g_stress_sec);
	fflush(stdout);

	for (int i = 0; i < NUM_READERS; i++) {
		rargs[i].ctx = &ctx;
		rargs[i].id = i;
		pthread_create(&rth[i], NULL, stress_reader_fn, &rargs[i]);
	}
	for (int i = 0; i < NUM_WRITERS; i++) {
		wargs[i].ctx = &ctx;
		wargs[i].id = i;
		pthread_create(&wth[i], NULL, stress_writer_fn, &wargs[i]);
	}

	for (int i = 0; i < NUM_WRITERS; i++)
		pthread_join(wth[i], NULL);
	for (int i = 0; i < NUM_READERS; i++)
		pthread_join(rth[i], NULL);

	uint64_t total_sent = 0, total_recv = 0, total_lost = 0;
	for (int w = 0; w < NUM_WRITERS; w++) {
		struct writer_tracker *wt = &ctx.trackers[w];
		total_sent += wt->sent_count;
		total_recv += wt->recv_count;
		for (uint64_t s = 0; s < wt->sent_count; s++) {
			size_t bi = (size_t)(s >> 3);
			uint8_t bm = (uint8_t)(1U << (s & 7U));
			if (!wt->bitmap || bi >= wt->bitmap_bytes ||
			    !(wt->bitmap[bi] & bm)) {
				total_lost++;
			}
		}
		free(wt->bitmap);
		pthread_mutex_destroy(&wt->mtx);
	}

	pthread_barrier_destroy(&ctx.start_barrier);
	pthread_mutex_destroy(&ctx.err_mtx);

	printf("  Summary: sent=%llu frames (%llu bytes), recv=%llu frames, "
	       "lost=%llu, dup=%llu, corrupt=%llu, short_io=%llu, bad_id=%llu\n",
	       (unsigned long long)total_sent,
	       (unsigned long long)(total_sent * ATOMIC_MAX),
	       (unsigned long long)total_recv,
	       (unsigned long long)total_lost,
	       (unsigned long long)ctx.err_dup,
	       (unsigned long long)ctx.err_corrupt,
	       (unsigned long long)ctx.err_short_io,
	       (unsigned long long)ctx.err_bad_id);

	if (total_sent == 0 || total_sent != total_recv || total_lost > 0 ||
	    ctx.err_dup > 0 || ctx.err_corrupt > 0 ||
	    ctx.err_short_io > 0 || ctx.err_bad_id > 0)
		return 1;

	return 0;
}

int main(int argc, char **argv)
{
	int opt;
	bool stress_only = false;

	while ((opt = getopt(argc, argv, "c:d:s")) != -1) {
		switch (opt) {
		case 'c':
			g_capacity = (size_t)strtoul(optarg, NULL, 10);
			break;
		case 'd':
			g_stress_sec = atoi(optarg);
			break;
		case 's':
			stress_only = true;
			break;
		default:
			fprintf(stderr, "Usage: %s [-c capacity] [-d stress_sec] [-s]\n", argv[0]);
			return 2;
		}
	}

	if (!stress_only) {
		run_tc("TC01", "Device nodes /dev/sbpipe0 & /dev/sbpipe1", tc01_device_nodes);
		run_tc("TC02", "Device isolation & capacity parameter", tc02_isolation_and_capacity);
		run_tc("TC03", "Stream device lseek() -> ESPIPE", tc03_stream_lseek);
		run_tc("TC04", "read() FIFO & buffer removal", tc04_read_fifo);
		run_tc("TC05", "read() blocks when empty & writer open", tc05_read_blocking);
		run_tc("TC06", "read() returns 0 (EOF) when no writer", tc06_read_eof);
		run_tc("TC07", "write() (>64B) stores max available bytes", tc07_write_partial_large);
		run_tc("TC08", "write() blocks when full until reader frees space", tc08_write_blocking);
		run_tc("TC09", "write() <=64B atomic & never interleaved", tc09_write_atomic_64);
		run_tc("TC10", "O_NONBLOCK returns EAGAIN", tc10_nonblock);
		run_tc("TC11", "Signal interrupts sleeping read/write -> EINTR", tc11_signal_interrupt);
		run_tc("TC12", "Invalid user pointer -> EFAULT, buffer unchanged", tc12_efault_unchanged);
		run_tc("TC13", "poll() readability & writability", tc13_poll);
	}

	run_tc("TC15", "Multi-threaded 4W x 4R stress test", tc15_stress_mt);

	printf("\n=== TEST SUMMARY: PASS=%d FAIL=%d ===\n", g_pass, g_fail);
	return (g_fail == 0) ? 0 : 1;
}
