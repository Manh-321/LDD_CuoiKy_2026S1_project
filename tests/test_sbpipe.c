#define _GNU_SOURCE

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#define DEV0        "/dev/sbpipe0"
#define DEV1        "/dev/sbpipe1"
#define FRAME_SIZE  64
#define FRAME_MAGIC 0x53425031U
#define NUM_WRITERS 4
#define NUM_READERS 4
#define TC09_PKTS   2000
#define INIT_WORDS  16384U
#define MAX_WORDS   (1U << 24)

struct sbpipe_frame {
	uint32_t magic;
	uint32_t writer_id;
	uint64_t seq;
	uint8_t  payload[44];
	uint32_t checksum;
};

static_assert(sizeof(struct sbpipe_frame) == FRAME_SIZE,
	      "sbpipe_frame must be exactly 64 bytes");

struct writer_tracker {
	pthread_mutex_t lock;
	uint64_t       *bits;
	size_t          num_words;
};

struct delayed_io_arg {
	int     fd;
	long    delay_ms;
	ssize_t result;
};

struct killer_arg {
	pthread_t target;
	long      delay_ms;
};

struct tc09_warg {
	int                id;
	pthread_barrier_t *barrier;
	int                ok;
};

struct tc09_rarg {
	pthread_barrier_t *barrier;
	int                ok;
};

struct tc15_warg {
	int                id;
	int                fd;
	long               deadline_ms;
	pthread_barrier_t *barrier;
	uint64_t           sent;
	uint64_t           short_io;
	uint64_t           io_err;
};

struct tc15_rarg {
	int                    fd;
	pthread_barrier_t     *barrier;
	struct writer_tracker *trackers;
	uint64_t               recv;
	uint64_t               dup;
	uint64_t               corrupt;
	uint64_t               short_io;
	uint64_t               bad_id;
	uint64_t               io_err;
};

static size_t g_capacity = 4096;
static int    g_duration = 60;
static int    g_pass     = 0;
static int    g_fail     = 0;

static volatile sig_atomic_t g_sig_caught = 0;

static void sigusr1_handler(int sig)
{
	(void)sig;
	g_sig_caught = 1;
}

static long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long)ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void sleep_ms(long ms)
{
	struct timespec ts;

	ts.tv_sec  = ms / 1000L;
	ts.tv_nsec = (ms % 1000L) * 1000000L;
	while (nanosleep(&ts, &ts) == -1 && errno == EINTR)
		;
}

static void drain_device(const char *path)
{
	uint8_t buf[4096];
	int fd = open(path, O_RDWR | O_NONBLOCK);

	if (fd < 0)
		return;
	for (;;) {
		ssize_t n = read(fd, buf, sizeof(buf));

		if (n > 0)
			continue;
		if (n == -1 && errno == EINTR)
			continue;
		break;
	}
	close(fd);
}

static int fill_bytes(int fd, size_t total)
{
	uint8_t buf[4096];
	size_t done = 0;

	memset(buf, 'X', sizeof(buf));
	while (done < total) {
		size_t chunk = total - done;
		ssize_t n;

		if (chunk > sizeof(buf))
			chunk = sizeof(buf);
		n = write(fd, buf, chunk);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (n == 0)
			return -1;
		done += (size_t)n;
	}
	return 0;
}

static uint32_t frame_checksum(const struct sbpipe_frame *f)
{
	const uint8_t *p = (const uint8_t *)f;
	size_t len = offsetof(struct sbpipe_frame, checksum);
	uint32_t h = 2166136261U;

	for (size_t i = 0; i < len; i++) {
		h ^= p[i];
		h *= 16777619U;
	}
	return h;
}

static void fill_payload(uint8_t out[44], uint32_t writer_id, uint64_t seq)
{
	for (size_t k = 0; k < 44; k++)
		out[k] = (uint8_t)((writer_id * 37U + (uint32_t)seq * 17U +
				    (uint32_t)k) & 0xFFU);
}

static int tracker_init(struct writer_tracker *t)
{
	if (pthread_mutex_init(&t->lock, NULL) != 0)
		return -1;
	t->bits = calloc(INIT_WORDS, sizeof(uint64_t));
	if (!t->bits) {
		pthread_mutex_destroy(&t->lock);
		return -1;
	}
	t->num_words = INIT_WORDS;
	return 0;
}

static void tracker_destroy(struct writer_tracker *t)
{
	free(t->bits);
	t->bits = NULL;
	t->num_words = 0;
	pthread_mutex_destroy(&t->lock);
}

static int tracker_mark(struct writer_tracker *t, uint64_t seq)
{
	size_t word = (size_t)(seq / 64U);
	uint64_t mask = UINT64_C(1) << (seq % 64U);
	int dup = 0;

	pthread_mutex_lock(&t->lock);
	if (word >= t->num_words) {
		size_t new_words = t->num_words;
		uint64_t *nb;

		while (new_words <= word) {
			if (new_words >= MAX_WORDS) {
				pthread_mutex_unlock(&t->lock);
				return -1;
			}
			new_words *= 2;
		}
		nb = realloc(t->bits, new_words * sizeof(uint64_t));
		if (!nb) {
			pthread_mutex_unlock(&t->lock);
			return -1;
		}
		memset(nb + t->num_words, 0,
		       (new_words - t->num_words) * sizeof(uint64_t));
		t->bits = nb;
		t->num_words = new_words;
	}
	if (t->bits[word] & mask)
		dup = 1;
	else
		t->bits[word] |= mask;
	pthread_mutex_unlock(&t->lock);
	return dup;
}

static void run_tc(const char *id, const char *desc, int (*fn)(void))
{
	printf("[RUN ] %s: %s\n", id, desc);
	fflush(stdout);

	drain_device(DEV0);
	drain_device(DEV1);

	if (fn() == 0) {
		printf("[PASS] %s\n", id);
		g_pass++;
	} else {
		printf("[FAIL] %s\n", id);
		g_fail++;
	}
	fflush(stdout);
}

/* TC01: Auto-created char devices with same major, minors 0 and 1 */
static int tc01_devnodes(void)
{
	struct stat st0, st1;

	if (stat(DEV0, &st0) != 0 || stat(DEV1, &st1) != 0)
		return -1;
	if (!S_ISCHR(st0.st_mode) || !S_ISCHR(st1.st_mode))
		return -1;
	if (major(st0.st_rdev) != major(st1.st_rdev))
		return -1;
	if (minor(st0.st_rdev) != 0 || minor(st1.st_rdev) != 1)
		return -1;
	return 0;
}

/* TC02: Device isolation and capacity enforcement */
static int tc02_isolation(void)
{
	const char s0[] = "DEV0_DATA";
	const char s1[] = "DEV1_OTHER";
	char buf[32];
	uint8_t b = 'Z';
	int fd0, fd1;
	ssize_t n;
	int err, ok = 0;

	fd0 = open(DEV0, O_RDWR | O_NONBLOCK);
	fd1 = open(DEV1, O_RDWR | O_NONBLOCK);
	if (fd0 < 0 || fd1 < 0)
		goto out;

	if (write(fd0, s0, sizeof(s0) - 1) != (ssize_t)(sizeof(s0) - 1))
		goto out;
	if (write(fd1, s1, sizeof(s1) - 1) != (ssize_t)(sizeof(s1) - 1))
		goto out;

	n = read(fd0, buf, sizeof(buf));
	if (n != (ssize_t)(sizeof(s0) - 1) || memcmp(buf, s0, (size_t)n) != 0)
		goto out;
	n = read(fd1, buf, sizeof(buf));
	if (n != (ssize_t)(sizeof(s1) - 1) || memcmp(buf, s1, (size_t)n) != 0)
		goto out;

	if (fill_bytes(fd0, g_capacity) != 0)
		goto out;

	n = write(fd0, &b, 1);
	err = errno;
	if (n != -1 || err != EAGAIN)
		goto out;

	if (write(fd1, &b, 1) != 1)
		goto out;
	ok = 1;

out:
	if (fd0 >= 0)
		close(fd0);
	if (fd1 >= 0)
		close(fd1);
	return ok ? 0 : -1;
}

/* TC03: Non-seekable stream device returns ESPIPE */
static int tc03_lseek(void)
{
	int whences[3] = { SEEK_SET, SEEK_CUR, SEEK_END };
	int fd = open(DEV0, O_RDWR | O_NONBLOCK);
	int ok = 1;

	if (fd < 0)
		return -1;
	for (int i = 0; i < 3; i++) {
		off_t pos = lseek(fd, 0, whences[i]);
		int err = errno;

		if (pos != (off_t)-1 || err != ESPIPE)
			ok = 0;
	}
	close(fd);
	return ok ? 0 : -1;
}

/* TC04: FIFO read order and buffer removal */
static int tc04_fifo(void)
{
	char buf[16];
	int fd = open(DEV0, O_RDWR | O_NONBLOCK);
	ssize_t n;
	int err, ok = 0;

	if (fd < 0)
		return -1;
	if (write(fd, "ABCDE", 5) != 5 || write(fd, "FGHIJ", 5) != 5)
		goto out;

	n = read(fd, buf, 3);
	if (n != 3 || memcmp(buf, "ABC", 3) != 0)
		goto out;
	n = read(fd, buf, 4);
	if (n != 4 || memcmp(buf, "DEFG", 4) != 0)
		goto out;
	n = read(fd, buf, 10);
	if (n != 3 || memcmp(buf, "HIJ", 3) != 0)
		goto out;
	n = read(fd, buf, 1);
	err = errno;
	if (n != -1 || err != EAGAIN)
		goto out;
	ok = 1;

out:
	close(fd);
	return ok ? 0 : -1;
}

static void *tc05_delayed_writer(void *arg)
{
	struct delayed_io_arg *a = arg;

	sleep_ms(a->delay_ms);
	a->result = write(a->fd, "WAKEUP", 6);
	return NULL;
}

/* TC05: Blocking read sleeps when empty and writer is open */
static int tc05_read_block(void)
{
	struct delayed_io_arg wa = { .fd = -1, .delay_ms = 200, .result = -1 };
	pthread_t th;
	char buf[16];
	int rfd, wfd;
	long t0, elapsed = 0;
	ssize_t n = -1;
	int ok = 0;

	rfd = open(DEV0, O_RDONLY);
	wfd = open(DEV0, O_WRONLY);
	if (rfd < 0 || wfd < 0)
		goto out;

	wa.fd = wfd;
	if (pthread_create(&th, NULL, tc05_delayed_writer, &wa) != 0)
		goto out;

	t0 = now_ms();
	n = read(rfd, buf, sizeof(buf));
	elapsed = now_ms() - t0;
	pthread_join(th, NULL);

	printf("  [INFO] TC05: waited=%ld ms, recv=%zd\n", elapsed, n);
	if (wa.result == 6 && n == 6 && memcmp(buf, "WAKEUP", 6) == 0 &&
	    elapsed >= 150)
		ok = 1;

out:
	if (rfd >= 0)
		close(rfd);
	if (wfd >= 0)
		close(wfd);
	return ok ? 0 : -1;
}

static void *tc06_delayed_closer(void *arg)
{
	struct delayed_io_arg *a = arg;

	sleep_ms(a->delay_ms);
	a->result = close(a->fd);
	return NULL;
}

/* TC06: read() returns 0 (EOF) immediately or after last writer closes */
static int tc06_read_eof(void)
{
	struct delayed_io_arg ca = { .fd = -1, .delay_ms = 150, .result = -1 };
	pthread_t th;
	char buf[16];
	int rfd, wfd;
	long t0, elapsed_b = 0;
	ssize_t ret_a = -1, ret_b = -1;

	rfd = open(DEV0, O_RDONLY);
	if (rfd < 0)
		return -1;
	ret_a = read(rfd, buf, sizeof(buf));
	close(rfd);

	rfd = open(DEV0, O_RDONLY);
	wfd = open(DEV0, O_WRONLY);
	if (rfd < 0 || wfd < 0) {
		if (rfd >= 0)
			close(rfd);
		if (wfd >= 0)
			close(wfd);
		return -1;
	}
	ca.fd = wfd;
	if (pthread_create(&th, NULL, tc06_delayed_closer, &ca) != 0) {
		close(rfd);
		close(wfd);
		return -1;
	}

	t0 = now_ms();
	ret_b = read(rfd, buf, sizeof(buf));
	elapsed_b = now_ms() - t0;
	pthread_join(th, NULL);
	close(rfd);

	printf("  [INFO] TC06: caseA_ret=%zd, caseB_ret=%zd, caseB_waited=%ld ms\n",
	       ret_a, ret_b, elapsed_b);
	if (ret_a == 0 && ret_b == 0 && elapsed_b >= 100)
		return 0;
	return -1;
}

/* TC07: write() > 64B stores maximum available space */
static int tc07_write_partial(void)
{
	uint8_t big[256];
	int fd;
	ssize_t n;

	if (g_capacity <= 100)
		return -1;
	memset(big, 'P', sizeof(big));

	fd = open(DEV0, O_RDWR | O_NONBLOCK);
	if (fd < 0)
		return -1;
	if (fill_bytes(fd, g_capacity - 100) != 0) {
		close(fd);
		return -1;
	}
	n = write(fd, big, sizeof(big));
	close(fd);
	return (n == 100) ? 0 : -1;
}

static void *tc08_delayed_reader(void *arg)
{
	struct delayed_io_arg *a = arg;
	uint8_t buf[64];

	sleep_ms(a->delay_ms);
	a->result = read(a->fd, buf, sizeof(buf));
	return NULL;
}

/* TC08: Blocking write sleeps when full until reader frees space */
static int tc08_write_block(void)
{
	struct delayed_io_arg ra = { .fd = -1, .delay_ms = 200, .result = -1 };
	pthread_t th;
	uint8_t data[64];
	int fd;
	long t0, elapsed = 0;
	ssize_t n = -1;
	int ok = 0;

	memset(data, 'W', sizeof(data));
	fd = open(DEV0, O_RDWR);
	if (fd < 0)
		return -1;
	if (fill_bytes(fd, g_capacity) != 0)
		goto out;

	ra.fd = fd;
	if (pthread_create(&th, NULL, tc08_delayed_reader, &ra) != 0)
		goto out;

	t0 = now_ms();
	n = write(fd, data, sizeof(data));
	elapsed = now_ms() - t0;
	pthread_join(th, NULL);

	printf("  [INFO] TC08: waited=%ld ms, wrote=%zd\n", elapsed, n);
	if (ra.result == 64 && n == 64 && elapsed >= 150)
		ok = 1;

out:
	close(fd);
	return ok ? 0 : -1;
}

static void *tc09_writer(void *arg)
{
	struct tc09_warg *a = arg;
	uint8_t pkt[64];
	int fd;

	memset(pkt, 'A' + a->id, sizeof(pkt));
	fd = open(DEV0, O_WRONLY);
	if (fd < 0)
		return NULL;

	pthread_barrier_wait(a->barrier);
	a->ok = 1;
	for (int i = 0; i < TC09_PKTS; i++) {
		ssize_t n;

		do {
			n = write(fd, pkt, sizeof(pkt));
		} while (n == -1 && errno == EINTR);
		if (n != (ssize_t)sizeof(pkt)) {
			a->ok = 0;
			break;
		}
	}
	close(fd);
	return NULL;
}

static void *tc09_reader(void *arg)
{
	struct tc09_rarg *a = arg;
	uint8_t pkt[64];
	int fd;
	int total = NUM_WRITERS * TC09_PKTS;

	fd = open(DEV0, O_RDONLY);
	if (fd < 0)
		return NULL;

	pthread_barrier_wait(a->barrier);
	a->ok = 1;
	for (int i = 0; i < total; i++) {
		ssize_t n;

		do {
			n = read(fd, pkt, sizeof(pkt));
		} while (n == -1 && errno == EINTR);
		if (n == 0) {
			a->ok = 0;
			break;
		}
		if (n != (ssize_t)sizeof(pkt)) {
			a->ok = 0;
			continue;
		}
		if (pkt[0] < 'A' || pkt[0] >= 'A' + NUM_WRITERS) {
			a->ok = 0;
			continue;
		}
		for (size_t k = 1; k < sizeof(pkt); k++) {
			if (pkt[k] != pkt[0]) {
				a->ok = 0;
				break;
			}
		}
	}
	close(fd);
	return NULL;
}

/* TC09: write() <= 64B is atomic and never interleaved */
static int tc09_atomic_64(void)
{
	pthread_barrier_t barrier;
	pthread_t wt[NUM_WRITERS], rt;
	struct tc09_warg wa[NUM_WRITERS];
	struct tc09_rarg ra = { 0 };
	uint8_t pkt[64];
	int fd, err, ok = 1;
	ssize_t n;

	if (g_capacity < 64)
		return -1;
	memset(pkt, 'Q', sizeof(pkt));

	/* (A) Leave 32B free and write 64B with O_NONBLOCK -> EAGAIN */
	fd = open(DEV0, O_RDWR | O_NONBLOCK);
	if (fd < 0)
		return -1;
	if (fill_bytes(fd, g_capacity - 32) != 0) {
		close(fd);
		return -1;
	}
	n = write(fd, pkt, sizeof(pkt));
	err = errno;
	close(fd);
	if (n != -1 || err != EAGAIN)
		return -1;

	/* (B) 4W x 2000 packets of 64B, 1R reads 8000 uniform packets */
	drain_device(DEV0);
	if (pthread_barrier_init(&barrier, NULL, NUM_WRITERS + 1) != 0)
		return -1;

	ra.barrier = &barrier;
	if (pthread_create(&rt, NULL, tc09_reader, &ra) != 0) {
		pthread_barrier_destroy(&barrier);
		return -1;
	}
	for (int i = 0; i < NUM_WRITERS; i++) {
		wa[i].id = i;
		wa[i].barrier = &barrier;
		wa[i].ok = 0;
		if (pthread_create(&wt[i], NULL, tc09_writer, &wa[i]) != 0) {
			pthread_barrier_destroy(&barrier);
			return -1;
		}
	}

	for (int i = 0; i < NUM_WRITERS; i++) {
		pthread_join(wt[i], NULL);
		if (!wa[i].ok)
			ok = 0;
	}
	pthread_join(rt, NULL);
	pthread_barrier_destroy(&barrier);
	if (!ra.ok)
		ok = 0;
	return ok ? 0 : -1;
}

/* TC10: O_NONBLOCK returns EAGAIN on empty read and full write */
static int tc10_nonblock(void)
{
	uint8_t b = 'N';
	int fd = open(DEV0, O_RDWR | O_NONBLOCK);
	ssize_t n;
	int err, ok = 0;

	if (fd < 0)
		return -1;
	n = read(fd, &b, 1);
	err = errno;
	if (n != -1 || err != EAGAIN)
		goto out;
	if (fill_bytes(fd, g_capacity) != 0)
		goto out;
	n = write(fd, &b, 1);
	err = errno;
	if (n != -1 || err != EAGAIN)
		goto out;
	ok = 1;

out:
	close(fd);
	return ok ? 0 : -1;
}

static void *tc11_killer(void *arg)
{
	struct killer_arg *a = arg;

	sleep_ms(a->delay_ms);
	pthread_kill(a->target, SIGUSR1);
	return NULL;
}

/* TC11: Signal interrupts sleeping read() and write() with EINTR */
static int tc11_signal(void)
{
	struct sigaction sa, old_sa;
	struct killer_arg ka;
	pthread_t th;
	uint8_t buf[64];
	int rfd = -1, wfd = -1, fd = -1;
	ssize_t ret_r = 0, ret_w = 0;
	int err_r = 0, err_w = 0, sig_r = 0, sig_w = 0;
	int ok = 0;

	memset(buf, 'S', sizeof(buf));
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = sigusr1_handler;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;
	if (sigaction(SIGUSR1, &sa, &old_sa) != 0)
		return -1;

	ka.target = pthread_self();
	ka.delay_ms = 150;

	/* Interrupt blocking read() */
	rfd = open(DEV0, O_RDONLY);
	wfd = open(DEV0, O_WRONLY);
	if (rfd < 0 || wfd < 0)
		goto out;
	g_sig_caught = 0;
	if (pthread_create(&th, NULL, tc11_killer, &ka) != 0)
		goto out;
	ret_r = read(rfd, buf, sizeof(buf));
	err_r = errno;
	sig_r = (int)g_sig_caught;
	pthread_join(th, NULL);
	close(rfd);
	close(wfd);
	rfd = wfd = -1;

	/* Interrupt blocking write() when full */
	fd = open(DEV0, O_RDWR);
	if (fd < 0 || fill_bytes(fd, g_capacity) != 0)
		goto out;
	g_sig_caught = 0;
	if (pthread_create(&th, NULL, tc11_killer, &ka) != 0)
		goto out;
	ret_w = write(fd, buf, sizeof(buf));
	err_w = errno;
	sig_w = (int)g_sig_caught;
	pthread_join(th, NULL);

	printf("  [INFO] TC11: read_ret=%zd errno=%d (%s), write_ret=%zd errno=%d (%s), sig_r=%d sig_w=%d\n",
	       ret_r, err_r, strerror(err_r),
	       ret_w, err_w, strerror(err_w), sig_r, sig_w);
	if (ret_r == -1 && err_r == EINTR && sig_r == 1 &&
	    ret_w == -1 && err_w == EINTR && sig_w == 1)
		ok = 1;

out:
	if (rfd >= 0)
		close(rfd);
	if (wfd >= 0)
		close(wfd);
	if (fd >= 0)
		close(fd);
	sigaction(SIGUSR1, &old_sa, NULL);
	return ok ? 0 : -1;
}

/* TC12: Invalid user pointer returns EFAULT and keeps buffer intact */
static int tc12_efault(void)
{
	const char sentinel[] = "KEEP_ME_SAFE";
	const size_t slen = sizeof(sentinel) - 1;
	char rb_buf[64];
	long page_sz = sysconf(_SC_PAGESIZE);
	void *bad = MAP_FAILED;
	int fd = -1;
	ssize_t ret_r = 0, ret_w = 0, rb_len = 0;
	int err_r = 0, err_w = 0, ok = 0;

	if (page_sz <= 0)
		page_sz = 4096;

	fd = open(DEV0, O_RDWR | O_NONBLOCK);
	if (fd < 0)
		return -1;
	if (write(fd, sentinel, slen) != (ssize_t)slen)
		goto out;

	bad = mmap(NULL, (size_t)page_sz, PROT_NONE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (bad == MAP_FAILED)
		goto out;

	ret_r = read(fd, bad, 16);
	err_r = errno;
	ret_w = write(fd, bad, 16);
	err_w = errno;
	munmap(bad, (size_t)page_sz);
	bad = MAP_FAILED;

	rb_len = read(fd, rb_buf, sizeof(rb_buf));
	printf("  [INFO] TC12: read_ret=%zd errno=%d (%s), write_ret=%zd errno=%d (%s), readback=\"%.*s\"\n",
	       ret_r, err_r, strerror(err_r),
	       ret_w, err_w, strerror(err_w),
	       (rb_len > 0) ? (int)rb_len : 0, rb_buf);

	if (ret_r == -1 && err_r == EFAULT &&
	    ret_w == -1 && err_w == EFAULT &&
	    rb_len == (ssize_t)slen && memcmp(rb_buf, sentinel, slen) == 0)
		ok = 1;

out:
	if (bad != MAP_FAILED)
		munmap(bad, (size_t)page_sz);
	if (fd >= 0)
		close(fd);
	return ok ? 0 : -1;
}

static void *tc13_delayed_writer(void *arg)
{
	struct delayed_io_arg *a = arg;

	sleep_ms(a->delay_ms);
	a->result = write(a->fd, "POLL", 4);
	return NULL;
}

/* TC13: poll() reports POLLOUT, POLLIN, blocking wake-up, and POLLHUP */
static int tc13_poll(void)
{
	struct delayed_io_arg wa = { .fd = -1, .delay_ms = 150, .result = -1 };
	struct pollfd pfd;
	pthread_t th;
	int fd = -1, rfd = -1, wfd = -1;
	short ev1 = 0, ev2 = 0, ev3 = 0, ev4 = 0, ev5 = 0;
	long t0, elapsed = 0;
	int ret, ok = 0;

	fd = open(DEV0, O_RDWR | O_NONBLOCK);
	if (fd < 0)
		return -1;

	/* (1) Empty -> POLLOUT only */
	pfd.fd = fd;
	pfd.events = POLLIN | POLLOUT;
	pfd.revents = 0;
	ret = poll(&pfd, 1, 0);
	ev1 = pfd.revents;
	if (ret != 1 || !(ev1 & POLLOUT) || (ev1 & POLLIN) || (ev1 & POLLHUP))
		goto out;

	/* (2) Partial (5B) -> POLLIN | POLLOUT */
	if (write(fd, "HELLO", 5) != 5)
		goto out;
	pfd.revents = 0;
	ret = poll(&pfd, 1, 0);
	ev2 = pfd.revents;
	if (ret != 1 || !(ev2 & POLLIN) || !(ev2 & POLLOUT))
		goto out;

	/* (3) Full -> POLLIN only */
	if (fill_bytes(fd, g_capacity - 5) != 0)
		goto out;
	pfd.revents = 0;
	ret = poll(&pfd, 1, 0);
	ev3 = pfd.revents;
	if (ret != 1 || !(ev3 & POLLIN) || (ev3 & POLLOUT))
		goto out;

	close(fd);
	fd = -1;
	drain_device(DEV0);

	/* (4) Blocking poll(POLLIN) woken by delayed writer */
	rfd = open(DEV0, O_RDONLY);
	wfd = open(DEV0, O_WRONLY);
	if (rfd < 0 || wfd < 0)
		goto out;

	wa.fd = wfd;
	if (pthread_create(&th, NULL, tc13_delayed_writer, &wa) != 0)
		goto out;

	pfd.fd = rfd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	t0 = now_ms();
	ret = poll(&pfd, 1, 2000);
	elapsed = now_ms() - t0;
	ev4 = pfd.revents;
	pthread_join(th, NULL);
	if (ret != 1 || wa.result != 4 || !(ev4 & POLLIN) ||
	    (ev4 & POLLHUP) || elapsed < 100)
		goto out;

	/* (5) Writer closed while 4B still buffered -> POLLIN | POLLHUP */
	close(wfd);
	wfd = -1;
	pfd.revents = 0;
	ret = poll(&pfd, 1, 1000);
	ev5 = pfd.revents;
	if (ret == 1 && (ev5 & POLLIN) && (ev5 & POLLHUP))
		ok = 1;

	printf("  [INFO] TC13: empty=0x%x partial=0x%x full=0x%x block=0x%x (%ld ms) hup=0x%x\n",
	       (unsigned)(unsigned short)ev1,
	       (unsigned)(unsigned short)ev2,
	       (unsigned)(unsigned short)ev3,
	       (unsigned)(unsigned short)ev4,
	       elapsed,
	       (unsigned)(unsigned short)ev5);

out:
	if (fd >= 0)
		close(fd);
	if (rfd >= 0)
		close(rfd);
	if (wfd >= 0)
		close(wfd);
	return ok ? 0 : -1;
}

static void *tc15_writer(void *arg)
{
	struct tc15_warg *a = arg;
	struct sbpipe_frame f;
	uint64_t seq = 0;

	pthread_barrier_wait(a->barrier);
	while (now_ms() < a->deadline_ms) {
		ssize_t n;

		f.magic = FRAME_MAGIC;
		f.writer_id = (uint32_t)a->id;
		f.seq = seq;
		fill_payload(f.payload, f.writer_id, f.seq);
		f.checksum = frame_checksum(&f);

		n = write(a->fd, &f, sizeof(f));
		if (n == FRAME_SIZE) {
			seq++;
		} else if (n == -1 && errno == EINTR) {
			continue;
		} else if (n >= 0) {
			a->short_io++;
			break;
		} else {
			a->io_err++;
			break;
		}
	}
	close(a->fd);
	a->fd = -1;
	a->sent = seq;
	return NULL;
}

static void *tc15_reader(void *arg)
{
	struct tc15_rarg *a = arg;
	struct sbpipe_frame f;
	uint8_t expected[44];

	pthread_barrier_wait(a->barrier);
	for (;;) {
		ssize_t n = read(a->fd, &f, sizeof(f));
		int rc;

		if (n == 0)
			break;
		if (n < 0) {
			if (errno == EINTR)
				continue;
			a->io_err++;
			break;
		}
		if (n != FRAME_SIZE) {
			a->short_io++;
			continue;
		}
		if (f.magic != FRAME_MAGIC || f.checksum != frame_checksum(&f)) {
			a->corrupt++;
			continue;
		}
		if (f.writer_id >= NUM_WRITERS) {
			a->bad_id++;
			continue;
		}
		fill_payload(expected, f.writer_id, f.seq);
		if (memcmp(f.payload, expected, sizeof(expected)) != 0) {
			a->corrupt++;
			continue;
		}
		rc = tracker_mark(&a->trackers[f.writer_id], f.seq);
		if (rc < 0) {
			a->corrupt++;
			continue;
		}
		if (rc == 1)
			a->dup++;
		else
			a->recv++;
	}
	close(a->fd);
	a->fd = -1;
	return NULL;
}

/* TC15: Multi-threaded 4W x 4R stress test with 64B FNV-1a frames */
static int tc15_stress(void)
{
	struct writer_tracker trackers[NUM_WRITERS];
	struct tc15_warg wargs[NUM_WRITERS];
	struct tc15_rarg rargs[NUM_READERS];
	pthread_t wt[NUM_WRITERS], rt[NUM_READERS];
	pthread_barrier_t barrier;
	int wfds[NUM_WRITERS], rfds[NUM_READERS];
	int tr_init = 0, bar_init = 0, ok = 0;
	long deadline;
	uint64_t total_sent = 0, total_recv = 0, lost = 0;
	uint64_t dup = 0, corrupt = 0, short_io = 0, bad_id = 0, io_err = 0;

	for (int i = 0; i < NUM_WRITERS; i++) {
		wfds[i] = -1;
		memset(&wargs[i], 0, sizeof(wargs[i]));
	}
	for (int i = 0; i < NUM_READERS; i++) {
		rfds[i] = -1;
		memset(&rargs[i], 0, sizeof(rargs[i]));
	}

	for (int i = 0; i < NUM_WRITERS; i++) {
		if (tracker_init(&trackers[i]) != 0)
			goto cleanup;
		tr_init++;
	}
	for (int i = 0; i < NUM_READERS; i++) {
		rfds[i] = open(DEV0, O_RDONLY);
		if (rfds[i] < 0)
			goto cleanup;
	}
	for (int i = 0; i < NUM_WRITERS; i++) {
		wfds[i] = open(DEV0, O_WRONLY);
		if (wfds[i] < 0)
			goto cleanup;
	}
	if (pthread_barrier_init(&barrier, NULL, NUM_WRITERS + NUM_READERS) != 0)
		goto cleanup;
	bar_init = 1;

	printf("Running 4W x 4R stress test for %d seconds...\n", g_duration);
	fflush(stdout);

	deadline = now_ms() + (long)g_duration * 1000L;
	for (int i = 0; i < NUM_READERS; i++) {
		rargs[i].fd = rfds[i];
		rargs[i].barrier = &barrier;
		rargs[i].trackers = trackers;
		rfds[i] = -1;
		if (pthread_create(&rt[i], NULL, tc15_reader, &rargs[i]) != 0)
			goto cleanup;
	}
	for (int i = 0; i < NUM_WRITERS; i++) {
		wargs[i].id = i;
		wargs[i].fd = wfds[i];
		wargs[i].deadline_ms = deadline;
		wargs[i].barrier = &barrier;
		wfds[i] = -1;
		if (pthread_create(&wt[i], NULL, tc15_writer, &wargs[i]) != 0)
			goto cleanup;
	}

	for (int i = 0; i < NUM_WRITERS; i++) {
		pthread_join(wt[i], NULL);
		total_sent += wargs[i].sent;
		short_io += wargs[i].short_io;
		io_err += wargs[i].io_err;
	}
	for (int i = 0; i < NUM_READERS; i++) {
		pthread_join(rt[i], NULL);
		total_recv += rargs[i].recv;
		dup += rargs[i].dup;
		corrupt += rargs[i].corrupt;
		short_io += rargs[i].short_io;
		bad_id += rargs[i].bad_id;
		io_err += rargs[i].io_err;
	}

	for (int w = 0; w < NUM_WRITERS; w++) {
		uint64_t sent = wargs[w].sent;
		struct writer_tracker *t = &trackers[w];
		size_t start_word = (size_t)(sent / 64U);
		unsigned int rem = (unsigned int)(sent % 64U);

		for (uint64_t s = 0; s < sent; s++) {
			size_t word = (size_t)(s / 64U);
			uint64_t mask = UINT64_C(1) << (s % 64U);

			if (word >= t->num_words || !(t->bits[word] & mask))
				lost++;
		}
		if (start_word < t->num_words && rem != 0) {
			uint64_t hi = t->bits[start_word] >> rem;

			if (hi)
				corrupt += (uint64_t)__builtin_popcountll(hi);
			start_word++;
		}
		for (size_t idx = start_word; idx < t->num_words; idx++) {
			if (t->bits[idx])
				corrupt += (uint64_t)__builtin_popcountll(t->bits[idx]);
		}
	}

	printf("  Summary: sent=%" PRIu64 " frames (%" PRIu64 " bytes), recv=%" PRIu64 " frames,\n"
	       "           lost=%" PRIu64 ", dup=%" PRIu64 ", corrupt=%" PRIu64
	       ", short_io=%" PRIu64 ", bad_id=%" PRIu64 "\n",
	       total_sent, total_sent * FRAME_SIZE, total_recv,
	       lost, dup, corrupt, short_io, bad_id);

	if (total_sent > 0 && total_sent == total_recv &&
	    lost == 0 && dup == 0 && corrupt == 0 &&
	    short_io == 0 && bad_id == 0 && io_err == 0)
		ok = 1;

cleanup:
	for (int i = 0; i < NUM_WRITERS; i++)
		if (wfds[i] >= 0)
			close(wfds[i]);
	for (int i = 0; i < NUM_READERS; i++)
		if (rfds[i] >= 0)
			close(rfds[i]);
	if (bar_init)
		pthread_barrier_destroy(&barrier);
	for (int i = 0; i < tr_init; i++)
		tracker_destroy(&trackers[i]);
	return ok ? 0 : -1;
}

int main(int argc, char **argv)
{
	int opt, stress_only = 0;

	while ((opt = getopt(argc, argv, "c:d:sh")) != -1) {
		switch (opt) {
		case 'c':
			g_capacity = (size_t)strtoull(optarg, NULL, 10);
			break;
		case 'd':
			g_duration = atoi(optarg);
			break;
		case 's':
			stress_only = 1;
			break;
		case 'h':
		default:
			fprintf(stderr,
				"Usage: %s [-c capacity] [-d duration_sec] [-s]\n",
				argv[0]);
			return (opt == 'h') ? 0 : 1;
		}
	}

	if (g_capacity < 64 || g_duration <= 0) {
		fprintf(stderr, "Invalid options: capacity=%zu duration=%d\n",
			g_capacity, g_duration);
		return 1;
	}

	if (stress_only) {
		run_tc("TC15", "Multi-threaded 4W x 4R stress test", tc15_stress);
	} else {
		run_tc("TC01", "Device nodes /dev/sbpipe0 & /dev/sbpipe1", tc01_devnodes);
		run_tc("TC02", "Device isolation & capacity parameter", tc02_isolation);
		run_tc("TC03", "Stream device lseek() -> ESPIPE", tc03_lseek);
		run_tc("TC04", "read() FIFO & buffer removal", tc04_fifo);
		run_tc("TC05", "read() blocks when empty & writer open", tc05_read_block);
		run_tc("TC06", "read() returns 0 (EOF) when no writer", tc06_read_eof);
		run_tc("TC07", "write() (>64B) stores max available bytes", tc07_write_partial);
		run_tc("TC08", "write() blocks when full until reader frees space", tc08_write_block);
		run_tc("TC09", "write() <=64B atomic & never interleaved", tc09_atomic_64);
		run_tc("TC10", "O_NONBLOCK returns EAGAIN", tc10_nonblock);
		run_tc("TC11", "Signal interrupts sleeping read/write -> EINTR", tc11_signal);
		run_tc("TC12", "Invalid user pointer -> EFAULT, buffer unchanged", tc12_efault);
		run_tc("TC13", "poll() readability, writability & POLLHUP", tc13_poll);
		run_tc("TC15", "Multi-threaded 4W x 4R stress test", tc15_stress);
	}

	printf("\nTest summary: PASS=%d FAIL=%d\n", g_pass, g_fail);
	return (g_fail == 0) ? 0 : 1;
}
