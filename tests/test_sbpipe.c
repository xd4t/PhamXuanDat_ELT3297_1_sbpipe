#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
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

#define DEFAULT_DEV0      "/dev/sbpipe0"
#define DEFAULT_DEV1      "/dev/sbpipe1"
#define DEFAULT_CAPACITY  4096U
#define ATOMIC_WRITE_MAX  64U
#define SBPIPE_PKT_MAGIC  0x53425031U /* "SBP1" */
#define MAX_TRACKED_SEQ   500000000ULL

static const char *g_dev0 = DEFAULT_DEV0;
static const char *g_dev1 = DEFAULT_DEV1;
static size_t g_capacity = DEFAULT_CAPACITY;
static int g_stress_duration = 60;
static int g_stress_writers = 4;
static int g_stress_readers = 4;

/* -------------------------------------------------------------------------
 * Utility helpers
 * ------------------------------------------------------------------------- */

static uint64_t monotonic_ms(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return 0;
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static void sleep_ms(unsigned int ms)
{
	struct timespec req;

	req.tv_sec = ms / 1000U;
	req.tv_nsec = (long)(ms % 1000U) * 1000000L;
	while (nanosleep(&req, &req) == -1 && errno == EINTR)
		;
}

static int drain_device(const char *path)
{
	int fd = open(path, O_RDONLY | O_NONBLOCK);
	uint8_t buf[512];
	ssize_t n;

	if (fd < 0)
		return -1;

	for (;;) {
		n = read(fd, buf, sizeof(buf));
		if (n > 0)
			continue;
		if (n == 0)
			break;
		if (errno == EINTR)
			continue;
		if (errno == EAGAIN || errno == EWOULDBLOCK)
			break;
		close(fd);
		return -1;
	}
	close(fd);
	return 0;
}

static ssize_t write_all_nonblock(int fd, const uint8_t *buf, size_t len)
{
	size_t total = 0;

	while (total < len) {
		ssize_t n = write(fd, buf + total, len - total);

		if (n > 0) {
			total += (size_t)n;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			break;
		return -1;
	}
	return (ssize_t)total;
}

static ssize_t write_all_blocking(int fd, const uint8_t *buf, size_t len)
{
	size_t total = 0;

	while (total < len) {
		ssize_t n = write(fd, buf + total, len - total);

		if (n > 0) {
			total += (size_t)n;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		return -1;
	}
	return (ssize_t)total;
}

static ssize_t read_exact_blocking(int fd, uint8_t *buf, size_t len)
{
	size_t total = 0;

	while (total < len) {
		ssize_t n = read(fd, buf + total, len - total);

		if (n > 0) {
			total += (size_t)n;
			continue;
		}
		if (n == 0)
			return (ssize_t)total;
		if (errno == EINTR)
			continue;
		return -1;
	}
	return (ssize_t)total;
}

/* IEEE 802.3 CRC-32 */
static uint32_t g_crc32_table[256];
static bool g_crc32_ready = false;

static void crc32_init(void)
{
	if (g_crc32_ready)
		return;
	for (uint32_t i = 0; i < 256U; i++) {
		uint32_t c = i;

		for (int j = 0; j < 8; j++) {
			if (c & 1U)
				c = 0xEDB88320U ^ (c >> 1);
			else
				c >>= 1;
		}
		g_crc32_table[i] = c;
	}
	g_crc32_ready = true;
}

static uint32_t crc32_calc(const void *data, size_t len)
{
	const uint8_t *p = (const uint8_t *)data;
	uint32_t c = 0xFFFFFFFFU;

	for (size_t i = 0; i < len; i++)
		c = g_crc32_table[(c ^ p[i]) & 0xFFU] ^ (c >> 8);
	return c ^ 0xFFFFFFFFU;
}

/* -------------------------------------------------------------------------
 * TC-01: Auto-create /dev/sbpipe0, /dev/sbpipe1 & complete independence
 * ------------------------------------------------------------------------- */
static int test_tc01_devices_independent(void)
{
	struct stat st0, st1;
	int fd0 = -1, fd1 = -1;
	const char msg0[] = "SBPIPE0_INDEPENDENT_DATA_AAAA";
	const char msg1[] = "SBPIPE1_INDEPENDENT_DATA_BBBB";
	char rbuf[64];
	uint8_t *fill = NULL;
	ssize_t n;
	int rc = -1;

	printf("[RUN ] TC-01: Auto-create /dev/sbpipe0, /dev/sbpipe1 & independence\n");

	if (stat(g_dev0, &st0) != 0 || !S_ISCHR(st0.st_mode)) {
		fprintf(stderr, "  FAIL: %s missing or not a char device (errno=%d)\n", g_dev0, errno);
		return -1;
	}
	if (stat(g_dev1, &st1) != 0 || !S_ISCHR(st1.st_mode)) {
		fprintf(stderr, "  FAIL: %s missing or not a char device (errno=%d)\n", g_dev1, errno);
		return -1;
	}
	if (major(st0.st_rdev) != major(st1.st_rdev) ||
	    minor(st0.st_rdev) == minor(st1.st_rdev)) {
		fprintf(stderr, "  FAIL: unexpected major/minor (%u:%u vs %u:%u)\n",
			major(st0.st_rdev), minor(st0.st_rdev),
			major(st1.st_rdev), minor(st1.st_rdev));
		return -1;
	}

	if (drain_device(g_dev0) != 0 || drain_device(g_dev1) != 0) {
		fprintf(stderr, "  FAIL: drain_device failed\n");
		return -1;
	}

	fd0 = open(g_dev0, O_RDWR | O_NONBLOCK);
	fd1 = open(g_dev1, O_RDWR | O_NONBLOCK);
	if (fd0 < 0 || fd1 < 0) {
		fprintf(stderr, "  FAIL: open failed (fd0=%d fd1=%d errno=%d)\n", fd0, fd1, errno);
		goto out;
	}

	if (write(fd0, msg0, sizeof(msg0) - 1) != (ssize_t)(sizeof(msg0) - 1) ||
	    write(fd1, msg1, sizeof(msg1) - 1) != (ssize_t)(sizeof(msg1) - 1)) {
		fprintf(stderr, "  FAIL: initial writes failed\n");
		goto out;
	}

	memset(rbuf, 0, sizeof(rbuf));
	n = read(fd1, rbuf, sizeof(rbuf));
	if (n != (ssize_t)(sizeof(msg1) - 1) || memcmp(rbuf, msg1, (size_t)n) != 0) {
		fprintf(stderr, "  FAIL: sbpipe1 data mismatch (n=%zd)\n", n);
		goto out;
	}

	memset(rbuf, 0, sizeof(rbuf));
	n = read(fd0, rbuf, sizeof(rbuf));
	if (n != (ssize_t)(sizeof(msg0) - 1) || memcmp(rbuf, msg0, (size_t)n) != 0) {
		fprintf(stderr, "  FAIL: sbpipe0 data mismatch (n=%zd)\n", n);
		goto out;
	}

	/* Fill sbpipe0 to full capacity; sbpipe1 must remain completely unaffected */
	fill = malloc(g_capacity);
	if (!fill) {
		fprintf(stderr, "  FAIL: malloc failed\n");
		goto out;
	}
	memset(fill, 0x5A, g_capacity);

	n = write_all_nonblock(fd0, fill, g_capacity);
	if (n != (ssize_t)g_capacity) {
		fprintf(stderr, "  FAIL: expected to fill sbpipe0 with %zu bytes, wrote %zd\n",
			g_capacity, n);
		goto out;
	}
	errno = 0;
	if (write(fd0, "X", 1) != -1 || errno != EAGAIN) {
		fprintf(stderr, "  FAIL: full sbpipe0 did not return EAGAIN (errno=%d)\n", errno);
		goto out;
	}

	/* sbpipe1 must still accept writes and reads immediately */
	if (write(fd1, "PING", 4) != 4) {
		fprintf(stderr, "  FAIL: write to sbpipe1 failed while sbpipe0 is full (errno=%d)\n",
			errno);
		goto out;
	}
	n = read(fd1, rbuf, 4);
	if (n != 4 || memcmp(rbuf, "PING", 4) != 0) {
		fprintf(stderr, "  FAIL: read from sbpipe1 failed while sbpipe0 is full\n");
		goto out;
	}

	printf("[PASS] TC-01 (major=%u, minors=%u,%u; state isolated)\n",
	       major(st0.st_rdev), minor(st0.st_rdev), minor(st1.st_rdev));
	rc = 0;

out:
	free(fill);
	if (fd0 >= 0)
		close(fd0);
	if (fd1 >= 0)
		close(fd1);
	(void)drain_device(g_dev0);
	(void)drain_device(g_dev1);
	return rc;
}

/* -------------------------------------------------------------------------
 * TC-02: Module parameter capacity (default 4096 and custom e.g. 256)
 * ------------------------------------------------------------------------- */
static int test_tc02_capacity(void)
{
	int fd = -1;
	uint8_t *wbuf = NULL;
	uint8_t *rbuf = NULL;
	size_t written = 0;
	ssize_t n;
	int rc = -1;

	printf("[RUN ] TC-02: Module capacity verification (expected=%zu bytes)\n", g_capacity);

	if (drain_device(g_dev0) != 0) {
		fprintf(stderr, "  FAIL: drain_device failed\n");
		return -1;
	}

	wbuf = malloc(g_capacity + 64U);
	rbuf = malloc(g_capacity + 64U);
	if (!wbuf || !rbuf) {
		fprintf(stderr, "  FAIL: malloc failed\n");
		goto out;
	}
	for (size_t i = 0; i < g_capacity + 64U; i++)
		wbuf[i] = (uint8_t)((i * 31U + 7U) & 0xFFU);

	fd = open(g_dev0, O_RDWR | O_NONBLOCK);
	if (fd < 0) {
		fprintf(stderr, "  FAIL: open(%s) failed (errno=%d)\n", g_dev0, errno);
		goto out;
	}

	/* Write byte-by-byte / small chunks until EAGAIN to measure exact capacity */
	while (written < g_capacity + 64U) {
		n = write(fd, &wbuf[written], 1);
		if (n == 1) {
			written++;
			continue;
		}
		if (n < 0 && errno == EAGAIN)
			break;
		if (n < 0 && errno == EINTR)
			continue;
		fprintf(stderr, "  FAIL: unexpected write error (n=%zd errno=%d)\n", n, errno);
		goto out;
	}

	if (written != g_capacity) {
		fprintf(stderr, "  FAIL: measured capacity=%zu, expected=%zu\n",
			written, g_capacity);
		goto out;
	}

	/* Read back all bytes and verify integrity */
	size_t total_read = 0;
	while (total_read < g_capacity) {
		n = read(fd, rbuf + total_read, g_capacity - total_read);
		if (n > 0) {
			total_read += (size_t)n;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		fprintf(stderr, "  FAIL: unexpected read error at %zu (n=%zd errno=%d)\n",
			total_read, n, errno);
		goto out;
	}

	if (memcmp(wbuf, rbuf, g_capacity) != 0) {
		fprintf(stderr, "  FAIL: data corruption during capacity test\n");
		goto out;
	}

	errno = 0;
	if (read(fd, rbuf, 1) != -1 || errno != EAGAIN) {
		fprintf(stderr, "  FAIL: expected EAGAIN after draining full buffer (errno=%d)\n",
			errno);
		goto out;
	}

	printf("[PASS] TC-02 (measured exact capacity=%zu bytes)\n", written);
	rc = 0;

out:
	free(wbuf);
	free(rbuf);
	if (fd >= 0)
		close(fd);
	(void)drain_device(g_dev0);
	return rc;
}

/* -------------------------------------------------------------------------
 * TC-03: lseek() returns -1 with errno == ESPIPE
 * ------------------------------------------------------------------------- */
static int test_tc03_lseek_espipe(void)
{
	const char *devs[2] = { g_dev0, g_dev1 };
	const int whences[3] = { SEEK_SET, SEEK_CUR, SEEK_END };

	printf("[RUN ] TC-03: lseek() returns -1 with errno == ESPIPE\n");

	for (int d = 0; d < 2; d++) {
		int fd = open(devs[d], O_RDWR);

		if (fd < 0) {
			fprintf(stderr, "  FAIL: open(%s) failed (errno=%d)\n", devs[d], errno);
			return -1;
		}
		for (int w = 0; w < 3; w++) {
			errno = 0;
			off_t off = lseek(fd, (off_t)(w * 10), whences[w]);

			if (off != (off_t)-1 || errno != ESPIPE) {
				fprintf(stderr,
					"  FAIL: lseek(%s, whence=%d) returned %jd, errno=%d (expected -1, ESPIPE)\n",
					devs[d], whences[w], (intmax_t)off, errno);
				close(fd);
				return -1;
			}
		}
		close(fd);
	}

	printf("[PASS] TC-03 (all lseek calls returned -1 with ESPIPE)\n");
	return 0;
}

/* -------------------------------------------------------------------------
 * TC-04: read() with data (FIFO order, consumed on read, partial reads, wrap)
 * ------------------------------------------------------------------------- */
static int test_tc04_read_fifo_partial(void)
{
	int wfd = -1, rfd = -1;
	uint8_t src[200], dst[200];
	uint8_t *wrap_w = NULL, *wrap_r = NULL;
	ssize_t n;
	int rc = -1;

	printf("[RUN ] TC-04: read() FIFO order, consumption, partial read & wrap-around\n");

	if (drain_device(g_dev0) != 0)
		return -1;

	wfd = open(g_dev0, O_WRONLY);
	rfd = open(g_dev0, O_RDONLY | O_NONBLOCK);
	if (wfd < 0 || rfd < 0) {
		fprintf(stderr, "  FAIL: open failed\n");
		goto out;
	}

	for (size_t i = 0; i < sizeof(src); i++)
		src[i] = (uint8_t)i;

	if (write_all_blocking(wfd, src, sizeof(src)) != (ssize_t)sizeof(src)) {
		fprintf(stderr, "  FAIL: write 200B failed\n");
		goto out;
	}

	/* Partial read 1: 50 bytes */
	n = read(rfd, dst, 50);
	if (n != 50 || memcmp(dst, src, 50) != 0) {
		fprintf(stderr, "  FAIL: partial read 1 expected 50B, got %zd\n", n);
		goto out;
	}

	/* Partial read 2: 75 bytes */
	n = read(rfd, dst, 75);
	if (n != 75 || memcmp(dst, src + 50, 75) != 0) {
		fprintf(stderr, "  FAIL: partial read 2 expected 75B, got %zd\n", n);
		goto out;
	}

	/* Partial read 3: ask for 200 bytes, only 75 remain */
	n = read(rfd, dst, 200);
	if (n != 75 || memcmp(dst, src + 125, 75) != 0) {
		fprintf(stderr, "  FAIL: partial read 3 expected 75B, got %zd\n", n);
		goto out;
	}

	/* Buffer must now be empty */
	errno = 0;
	n = read(rfd, dst, 16);
	if (n != -1 || errno != EAGAIN) {
		fprintf(stderr, "  FAIL: expected empty buffer (EAGAIN), got n=%zd errno=%d\n",
			n, errno);
		goto out;
	}

	/* Ring buffer wrap-around test */
	size_t chunk_a = (g_capacity * 3U) / 4U;
	size_t chunk_b = g_capacity / 2U;
	size_t chunk_c = (g_capacity * 5U) / 8U;
	size_t total_w = chunk_a + chunk_c;

	wrap_w = malloc(total_w);
	wrap_r = malloc(total_w);
	if (!wrap_w || !wrap_r)
		goto out;

	for (size_t i = 0; i < total_w; i++)
		wrap_w[i] = (uint8_t)((i * 17U + 3U) & 0xFFU);

	if (write_all_blocking(wfd, wrap_w, chunk_a) != (ssize_t)chunk_a) {
		fprintf(stderr, "  FAIL: wrap write chunk_a failed\n");
		goto out;
	}
	if (read_exact_blocking(rfd, wrap_r, chunk_b) != (ssize_t)chunk_b) {
		fprintf(stderr, "  FAIL: wrap read chunk_b failed\n");
		goto out;
	}
	if (write_all_blocking(wfd, wrap_w + chunk_a, chunk_c) != (ssize_t)chunk_c) {
		fprintf(stderr, "  FAIL: wrap write chunk_c failed\n");
		goto out;
	}
	if (read_exact_blocking(rfd, wrap_r + chunk_b, total_w - chunk_b) !=
	    (ssize_t)(total_w - chunk_b)) {
		fprintf(stderr, "  FAIL: wrap read remainder failed\n");
		goto out;
	}
	if (memcmp(wrap_w, wrap_r, total_w) != 0) {
		fprintf(stderr, "  FAIL: wrap-around FIFO data mismatch\n");
		goto out;
	}

	printf("[PASS] TC-04 (FIFO, partial reads, and wrap-around verified)\n");
	rc = 0;

out:
	free(wrap_w);
	free(wrap_r);
	if (rfd >= 0)
		close(rfd);
	if (wfd >= 0)
		close(wfd);
	(void)drain_device(g_dev0);
	return rc;
}

/* -------------------------------------------------------------------------
 * TC-05: read() when empty & writer open -> sleeps -> wakes on data
 * ------------------------------------------------------------------------- */
struct blocking_io_ctx {
	int fd;
	uint8_t buf[64];
	size_t len;
	atomic_int started;
	atomic_int done;
	ssize_t ret;
	int err;
	uint64_t t_start;
	uint64_t t_end;
};

static void *blocking_reader_fn(void *arg)
{
	struct blocking_io_ctx *ctx = (struct blocking_io_ctx *)arg;

	ctx->t_start = monotonic_ms();
	atomic_store(&ctx->started, 1);
	errno = 0;
	ctx->ret = read(ctx->fd, ctx->buf, ctx->len);
	ctx->err = errno;
	ctx->t_end = monotonic_ms();
	atomic_store(&ctx->done, 1);
	return NULL;
}

static void *blocking_writer_fn(void *arg)
{
	struct blocking_io_ctx *ctx = (struct blocking_io_ctx *)arg;

	ctx->t_start = monotonic_ms();
	atomic_store(&ctx->started, 1);
	errno = 0;
	ctx->ret = write(ctx->fd, ctx->buf, ctx->len);
	ctx->err = errno;
	ctx->t_end = monotonic_ms();
	atomic_store(&ctx->done, 1);
	return NULL;
}

static int test_tc05_read_blocks_and_wakes(void)
{
	int wfd = -1, rfd = -1;
	struct blocking_io_ctx ctx;
	pthread_t tid;
	const char msg[] = "WAKEUP_DATA_1234";
	uint64_t t_write;
	int rc = -1;

	printf("[RUN ] TC-05: read() blocks when empty with writer open, wakes on write\n");

	if (drain_device(g_dev0) != 0)
		return -1;

	wfd = open(g_dev0, O_WRONLY);
	rfd = open(g_dev0, O_RDONLY);
	if (wfd < 0 || rfd < 0) {
		fprintf(stderr, "  FAIL: open failed\n");
		goto out;
	}

	memset(&ctx, 0, sizeof(ctx));
	ctx.fd = rfd;
	ctx.len = sizeof(ctx.buf);
	atomic_init(&ctx.started, 0);
	atomic_init(&ctx.done, 0);

	if (pthread_create(&tid, NULL, blocking_reader_fn, &ctx) != 0) {
		fprintf(stderr, "  FAIL: pthread_create failed\n");
		goto out;
	}

	while (!atomic_load(&ctx.started))
		sleep_ms(1);
	sleep_ms(150);

	if (atomic_load(&ctx.done) != 0) {
		fprintf(stderr, "  FAIL: reader returned prematurely (ret=%zd err=%d)\n",
			ctx.ret, ctx.err);
		pthread_join(tid, NULL);
		goto out;
	}

	t_write = monotonic_ms();
	if (write(wfd, msg, sizeof(msg) - 1) != (ssize_t)(sizeof(msg) - 1)) {
		fprintf(stderr, "  FAIL: writer failed to write wakeup data\n");
		close(wfd);
		wfd = -1;
		pthread_join(tid, NULL);
		goto out;
	}

	pthread_join(tid, NULL);

	if (ctx.ret != (ssize_t)(sizeof(msg) - 1) ||
	    memcmp(ctx.buf, msg, sizeof(msg) - 1) != 0) {
		fprintf(stderr, "  FAIL: reader data mismatch (ret=%zd err=%d)\n",
			ctx.ret, ctx.err);
		goto out;
	}
	if (ctx.t_end - ctx.t_start < 100ULL) {
		fprintf(stderr, "  FAIL: reader did not sleep long enough (%" PRIu64 " ms)\n",
			ctx.t_end - ctx.t_start);
		goto out;
	}
	if (ctx.t_end > t_write + 500ULL) {
		fprintf(stderr, "  FAIL: reader wakeup latency too high (%" PRIu64 " ms)\n",
			ctx.t_end - t_write);
		goto out;
	}

	printf("[PASS] TC-05 (slept %" PRIu64 " ms, woke in %" PRIu64 " ms)\n",
	       ctx.t_end - ctx.t_start,
	       ctx.t_end >= t_write ? ctx.t_end - t_write : 0ULL);
	rc = 0;

out:
	if (rfd >= 0)
		close(rfd);
	if (wfd >= 0)
		close(wfd);
	return rc;
}

/* -------------------------------------------------------------------------
 * TC-06: read() when empty & no writers -> EOF (immediate and sleeping)
 * ------------------------------------------------------------------------- */
static int test_tc06_read_eof(void)
{
	int rfd = -1, wfd1 = -1, wfd2 = -1;
	uint8_t buf[32];
	struct blocking_io_ctx ctx;
	pthread_t tid;
	ssize_t n;
	int rc = -1;

	printf("[RUN ] TC-06: read() returns 0 (EOF) when empty & no writers (immediate + sleeping)\n");

	if (drain_device(g_dev0) != 0)
		return -1;

	/* Part A: immediate EOF when no writers are open */
	rfd = open(g_dev0, O_RDONLY);
	if (rfd < 0) {
		fprintf(stderr, "  FAIL: open(O_RDONLY) failed\n");
		return -1;
	}
	n = read(rfd, buf, sizeof(buf));
	close(rfd);
	rfd = -1;
	if (n != 0) {
		fprintf(stderr, "  FAIL: immediate EOF expected 0, got %zd (errno=%d)\n",
			n, errno);
		return -1;
	}

	/* Part B: sleeping reader wakes with 0 ONLY after the last writer closes */
	wfd1 = open(g_dev0, O_WRONLY);
	wfd2 = open(g_dev0, O_WRONLY);
	rfd = open(g_dev0, O_RDONLY);
	if (wfd1 < 0 || wfd2 < 0 || rfd < 0) {
		fprintf(stderr, "  FAIL: open failed in Part B\n");
		goto out;
	}

	memset(&ctx, 0, sizeof(ctx));
	ctx.fd = rfd;
	ctx.len = sizeof(ctx.buf);
	atomic_init(&ctx.started, 0);
	atomic_init(&ctx.done, 0);

	if (pthread_create(&tid, NULL, blocking_reader_fn, &ctx) != 0) {
		fprintf(stderr, "  FAIL: pthread_create failed\n");
		goto out;
	}

	while (!atomic_load(&ctx.started))
		sleep_ms(1);
	sleep_ms(100);
	if (atomic_load(&ctx.done) != 0) {
		fprintf(stderr, "  FAIL: reader returned while 2 writers open\n");
		pthread_join(tid, NULL);
		goto out;
	}

	/* Close first writer: 1 writer still open, reader MUST stay asleep */
	close(wfd1);
	wfd1 = -1;
	sleep_ms(100);
	if (atomic_load(&ctx.done) != 0) {
		fprintf(stderr, "  FAIL: reader returned while 1 writer still open\n");
		pthread_join(tid, NULL);
		goto out;
	}

	/* Close last writer: reader MUST wake up and return 0 */
	uint64_t t_close = monotonic_ms();
	close(wfd2);
	wfd2 = -1;

	pthread_join(tid, NULL);

	if (ctx.ret != 0) {
		fprintf(stderr, "  FAIL: sleeping reader expected EOF (0), got %zd (err=%d)\n",
			ctx.ret, ctx.err);
		goto out;
	}
	if (ctx.t_end > t_close + 500ULL) {
		fprintf(stderr, "  FAIL: EOF wakeup latency too high (%" PRIu64 " ms)\n",
			ctx.t_end - t_close);
		goto out;
	}

	printf("[PASS] TC-06 (immediate EOF and sleeping-reader EOF verified)\n");
	rc = 0;

out:
	if (wfd1 >= 0)
		close(wfd1);
	if (wfd2 >= 0)
		close(wfd2);
	if (rfd >= 0)
		close(rfd);
	return rc;
}

/* -------------------------------------------------------------------------
 * TC-07: write() when space available -> partial write (>64B) returns saved count
 * ------------------------------------------------------------------------- */
static int test_tc07_write_partial(void)
{
	int wfd = -1, rfd = -1;
	size_t free_space = 100U;
	size_t prefill;
	uint8_t *prebuf = NULL;
	uint8_t bigbuf[512];
	uint8_t *verify = NULL;
	ssize_t n;
	int rc = -1;

	printf("[RUN ] TC-07: write() partial write (>64B) saves max available bytes\n");

	if (g_capacity <= 128U) {
		fprintf(stderr, "  FAIL: capacity too small (%zu)\n", g_capacity);
		return -1;
	}
	prefill = g_capacity - free_space;

	if (drain_device(g_dev0) != 0)
		return -1;

	prebuf = malloc(prefill);
	verify = malloc(g_capacity);
	if (!prebuf || !verify)
		goto out;

	memset(prebuf, 0x33, prefill);
	for (size_t i = 0; i < sizeof(bigbuf); i++)
		bigbuf[i] = (uint8_t)(0x80U + (i & 0x7FU));

	wfd = open(g_dev0, O_WRONLY);
	rfd = open(g_dev0, O_RDONLY | O_NONBLOCK);
	if (wfd < 0 || rfd < 0) {
		fprintf(stderr, "  FAIL: open failed\n");
		goto out;
	}

	if (write_all_blocking(wfd, prebuf, prefill) != (ssize_t)prefill) {
		fprintf(stderr, "  FAIL: prefill write failed\n");
		goto out;
	}

	/* Write 512B (>64B) when exactly 100B are free: must save 100B and return 100 */
	n = write(wfd, bigbuf, sizeof(bigbuf));
	if (n != (ssize_t)free_space) {
		fprintf(stderr, "  FAIL: partial write expected %zu, got %zd (errno=%d)\n",
			free_space, n, errno);
		goto out;
	}

	/* Verify exact buffer contents: prebuf + first 100 bytes of bigbuf */
	if (read_exact_blocking(rfd, verify, g_capacity) != (ssize_t)g_capacity) {
		fprintf(stderr, "  FAIL: verification read failed\n");
		goto out;
	}
	if (memcmp(verify, prebuf, prefill) != 0 ||
	    memcmp(verify + prefill, bigbuf, free_space) != 0) {
		fprintf(stderr, "  FAIL: verification content mismatch\n");
		goto out;
	}

	printf("[PASS] TC-07 (partial write returned %zd/%zu bytes accurately)\n",
	       n, sizeof(bigbuf));
	rc = 0;

out:
	free(prebuf);
	free(verify);
	if (rfd >= 0)
		close(rfd);
	if (wfd >= 0)
		close(wfd);
	(void)drain_device(g_dev0);
	return rc;
}

/* -------------------------------------------------------------------------
 * TC-08: write() when buffer full -> sleeps -> resumes when reader frees space
 * ------------------------------------------------------------------------- */
static int test_tc08_write_blocks_and_wakes(void)
{
	int wfd = -1, rfd = -1;
	uint8_t *fill = NULL;
	uint8_t *drainbuf = NULL;
	struct blocking_io_ctx ctx;
	pthread_t tid;
	const char tail_msg[] = "UNBLOCK_WRITER_!";
	uint64_t t_read;
	int rc = -1;

	printf("[RUN ] TC-08: write() blocks when full, resumes when reader frees space\n");

	if (drain_device(g_dev0) != 0)
		return -1;

	fill = malloc(g_capacity);
	drainbuf = malloc(g_capacity);
	if (!fill || !drainbuf)
		goto out;
	memset(fill, 0xCC, g_capacity);

	wfd = open(g_dev0, O_WRONLY);
	rfd = open(g_dev0, O_RDONLY);
	if (wfd < 0 || rfd < 0) {
		fprintf(stderr, "  FAIL: open failed\n");
		goto out;
	}

	if (write_all_blocking(wfd, fill, g_capacity) != (ssize_t)g_capacity) {
		fprintf(stderr, "  FAIL: filling buffer failed\n");
		goto out;
	}

	memset(&ctx, 0, sizeof(ctx));
	ctx.fd = wfd;
	memcpy(ctx.buf, tail_msg, sizeof(tail_msg) - 1);
	ctx.len = sizeof(tail_msg) - 1;
	atomic_init(&ctx.started, 0);
	atomic_init(&ctx.done, 0);

	if (pthread_create(&tid, NULL, blocking_writer_fn, &ctx) != 0) {
		fprintf(stderr, "  FAIL: pthread_create failed\n");
		goto out;
	}

	while (!atomic_load(&ctx.started))
		sleep_ms(1);
	sleep_ms(150);

	if (atomic_load(&ctx.done) != 0) {
		fprintf(stderr, "  FAIL: writer returned prematurely on full buffer (ret=%zd err=%d)\n",
			ctx.ret, ctx.err);
		pthread_join(tid, NULL);
		goto out;
	}

	/* Free 128 bytes so the sleeping writer wakes up */
	t_read = monotonic_ms();
	if (read_exact_blocking(rfd, drainbuf, 128) != 128) {
		fprintf(stderr, "  FAIL: reader failed to free 128 bytes\n");
		pthread_join(tid, NULL);
		goto out;
	}

	pthread_join(tid, NULL);

	if (ctx.ret != (ssize_t)(sizeof(tail_msg) - 1)) {
		fprintf(stderr, "  FAIL: writer expected %zu, got %zd (err=%d)\n",
			sizeof(tail_msg) - 1, ctx.ret, ctx.err);
		goto out;
	}
	if (ctx.t_end - ctx.t_start < 100ULL) {
		fprintf(stderr, "  FAIL: writer did not sleep long enough (%" PRIu64 " ms)\n",
			ctx.t_end - ctx.t_start);
		goto out;
	}
	if (ctx.t_end > t_read + 500ULL) {
		fprintf(stderr, "  FAIL: writer wakeup latency too high (%" PRIu64 " ms)\n",
			ctx.t_end - t_read);
		goto out;
	}

	/* Verify the 16-byte message sits cleanly at the tail of the stream */
	size_t rem = g_capacity - 128U + (sizeof(tail_msg) - 1);
	if (read_exact_blocking(rfd, drainbuf, rem) != (ssize_t)rem) {
		fprintf(stderr, "  FAIL: failed reading remaining %zu bytes\n", rem);
		goto out;
	}
	if (memcmp(drainbuf + (g_capacity - 128U), tail_msg, sizeof(tail_msg) - 1) != 0) {
		fprintf(stderr, "  FAIL: tail message corrupted\n");
		goto out;
	}

	printf("[PASS] TC-08 (slept %" PRIu64 " ms, woke in %" PRIu64 " ms)\n",
	       ctx.t_end - ctx.t_start,
	       ctx.t_end >= t_read ? ctx.t_end - t_read : 0ULL);
	rc = 0;

out:
	free(fill);
	free(drainbuf);
	if (rfd >= 0)
		close(rfd);
	if (wfd >= 0)
		close(wfd);
	(void)drain_device(g_dev0);
	return rc;
}

/* -------------------------------------------------------------------------
 * TC-09: Concurrent atomic writes <= 64B (8 writers x 2000 x 64B, odd-chunk read)
 * ------------------------------------------------------------------------- */
#define TC09_WRITERS     8U
#define TC09_PER_WRITER  2000U

struct tc09_writer_arg {
	uint32_t id;
	pthread_barrier_t *barrier;
	atomic_uint_fast64_t *write_errors;
};

static void *tc09_writer_fn(void *arg)
{
	struct tc09_writer_arg *wa = (struct tc09_writer_arg *)arg;
	uint8_t rec[ATOMIC_WRITE_MAX];
	int fd = open(g_dev0, O_WRONLY);

	pthread_barrier_wait(wa->barrier);

	if (fd < 0) {
		atomic_fetch_add(wa->write_errors, 1);
		return NULL;
	}

	for (uint32_t seq = 0; seq < TC09_PER_WRITER; seq++) {
		rec[0] = 0xA5U;
		rec[1] = (uint8_t)wa->id;
		rec[2] = (uint8_t)(seq & 0xFFU);
		rec[3] = (uint8_t)((seq >> 8) & 0xFFU);
		rec[4] = (uint8_t)((seq >> 16) & 0xFFU);
		rec[5] = (uint8_t)((seq >> 24) & 0xFFU);
		memset(rec + 6, (int)(0x41U + wa->id), ATOMIC_WRITE_MAX - 6U);

		ssize_t n;
		do {
			n = write(fd, rec, ATOMIC_WRITE_MAX);
		} while (n < 0 && errno == EINTR);

		if (n != (ssize_t)ATOMIC_WRITE_MAX) {
			atomic_fetch_add(wa->write_errors, 1);
			break;
		}
	}

	close(fd);
	return NULL;
}

struct tc09_reader_arg {
	int rfd;
	pthread_barrier_t *barrier;
	uint64_t frames_ok;
	uint64_t interleave_errors;
	uint64_t seq_errors;
	uint64_t leftover_bytes;
	uint32_t expected_seq[TC09_WRITERS];
};

static void *tc09_reader_fn(void *arg)
{
	struct tc09_reader_arg *ra = (struct tc09_reader_arg *)arg;
	uint8_t rbuf[37]; /* odd size forces non-64B-aligned free space in ring buffer */
	uint8_t frame[ATOMIC_WRITE_MAX];
	size_t frame_pos = 0;

	pthread_barrier_wait(ra->barrier);

	for (;;) {
		ssize_t n = read(ra->rfd, rbuf, sizeof(rbuf));

		if (n < 0) {
			if (errno == EINTR)
				continue;
			ra->interleave_errors++;
			break;
		}
		if (n == 0)
			break;

		for (ssize_t i = 0; i < n; i++) {
			frame[frame_pos++] = rbuf[i];
			if (frame_pos == ATOMIC_WRITE_MAX) {
				frame_pos = 0;
				uint8_t magic = frame[0];
				uint8_t wid = frame[1];
				uint32_t seq = (uint32_t)frame[2] |
					       ((uint32_t)frame[3] << 8) |
					       ((uint32_t)frame[4] << 16) |
					       ((uint32_t)frame[5] << 24);
				bool ok = (magic == 0xA5U && wid < TC09_WRITERS);

				if (ok) {
					uint8_t expect_fill = (uint8_t)(0x41U + wid);
					for (size_t k = 6; k < ATOMIC_WRITE_MAX; k++) {
						if (frame[k] != expect_fill) {
							ok = false;
							break;
						}
					}
				}
				if (!ok) {
					ra->interleave_errors++;
				} else if (seq != ra->expected_seq[wid]) {
					ra->seq_errors++;
					ra->expected_seq[wid] = seq + 1U;
				} else {
					ra->expected_seq[wid]++;
					ra->frames_ok++;
				}
			}
		}
	}
	ra->leftover_bytes = frame_pos;
	return NULL;
}

static int test_tc09_atomic_write_64b(void)
{
	pthread_t wtids[TC09_WRITERS];
	pthread_t rtid;
	struct tc09_writer_arg wargs[TC09_WRITERS];
	struct tc09_reader_arg rarg;
	pthread_barrier_t barrier;
	atomic_uint_fast64_t write_errors;
	int rfd = -1;
	int rc = -1;

	printf("[RUN ] TC-09: %u concurrent writers x %u atomic 64B writes (0 interleaving)\n",
	       TC09_WRITERS, TC09_PER_WRITER);

	if (drain_device(g_dev0) != 0)
		return -1;

	rfd = open(g_dev0, O_RDONLY);
	if (rfd < 0) {
		fprintf(stderr, "  FAIL: open(O_RDONLY) failed\n");
		return -1;
	}

	atomic_init(&write_errors, 0);
	memset(&rarg, 0, sizeof(rarg));
	rarg.rfd = rfd;
	rarg.barrier = &barrier;

	if (pthread_barrier_init(&barrier, NULL, TC09_WRITERS + 1U) != 0) {
		fprintf(stderr, "  FAIL: pthread_barrier_init failed\n");
		close(rfd);
		return -1;
	}

	if (pthread_create(&rtid, NULL, tc09_reader_fn, &rarg) != 0) {
		fprintf(stderr, "  FAIL: reader thread creation failed\n");
		pthread_barrier_destroy(&barrier);
		close(rfd);
		return -1;
	}

	for (uint32_t i = 0; i < TC09_WRITERS; i++) {
		wargs[i].id = i;
		wargs[i].barrier = &barrier;
		wargs[i].write_errors = &write_errors;
		if (pthread_create(&wtids[i], NULL, tc09_writer_fn, &wargs[i]) != 0) {
			fprintf(stderr, "  FAIL: writer thread %u creation failed\n", i);
			/* Let already-started threads fail gracefully? Fatal setup error. */
			return -1;
		}
	}

	for (uint32_t i = 0; i < TC09_WRITERS; i++)
		pthread_join(wtids[i], NULL);
	pthread_join(rtid, NULL);
	pthread_barrier_destroy(&barrier);
	close(rfd);

	uint64_t expected_total = (uint64_t)TC09_WRITERS * (uint64_t)TC09_PER_WRITER;
	uint64_t werr = atomic_load(&write_errors);

	if (werr != 0 || rarg.interleave_errors != 0 || rarg.seq_errors != 0 ||
	    rarg.leftover_bytes != 0 || rarg.frames_ok != expected_total) {
		fprintf(stderr,
			"  FAIL: frames_ok=%" PRIu64 "/%" PRIu64 " write_err=%" PRIu64
			" interleave_err=%" PRIu64 " seq_err=%" PRIu64 " leftover=%" PRIu64 "\n",
			rarg.frames_ok, expected_total, werr,
			rarg.interleave_errors, rarg.seq_errors, rarg.leftover_bytes);
		goto out;
	}

	printf("[PASS] TC-09 (%" PRIu64 " x 64B frames verified, 0 interleaving)\n",
	       rarg.frames_ok);
	rc = 0;

out:
	(void)drain_device(g_dev0);
	return rc;
}

/* -------------------------------------------------------------------------
 * TC-10: O_NONBLOCK on read (empty), write (full), and write 64B (<64B free)
 * ------------------------------------------------------------------------- */
static int test_tc10_nonblock(void)
{
	int wfd = -1, rfd = -1;
	uint8_t *fill = NULL;
	uint8_t buf64[64];
	ssize_t n;
	int rc = -1;

	printf("[RUN ] TC-10: O_NONBLOCK read(empty), write(full), write(64B with <64B free)\n");

	if (drain_device(g_dev0) != 0)
		return -1;

	fill = malloc(g_capacity);
	if (!fill)
		return -1;
	memset(fill, 0x77, g_capacity);
	memset(buf64, 0x88, sizeof(buf64));

	wfd = open(g_dev0, O_WRONLY | O_NONBLOCK);
	rfd = open(g_dev0, O_RDONLY | O_NONBLOCK);
	if (wfd < 0 || rfd < 0) {
		fprintf(stderr, "  FAIL: open(O_NONBLOCK) failed\n");
		goto out;
	}

	/* 10a: read() on empty buffer with writer open -> EAGAIN */
	errno = 0;
	n = read(rfd, buf64, sizeof(buf64));
	if (n != -1 || errno != EAGAIN) {
		fprintf(stderr, "  FAIL: 10a read(empty, O_NONBLOCK) got n=%zd errno=%d\n",
			n, errno);
		goto out;
	}

	/* 10b: write() on full buffer -> EAGAIN */
	if (write_all_nonblock(wfd, fill, g_capacity) != (ssize_t)g_capacity) {
		fprintf(stderr, "  FAIL: 10b failed to fill buffer\n");
		goto out;
	}
	errno = 0;
	n = write(wfd, "X", 1);
	if (n != -1 || errno != EAGAIN) {
		fprintf(stderr, "  FAIL: 10b write(1B, full, O_NONBLOCK) got n=%zd errno=%d\n",
			n, errno);
		goto out;
	}
	errno = 0;
	n = write(wfd, buf64, 64);
	if (n != -1 || errno != EAGAIN) {
		fprintf(stderr, "  FAIL: 10b write(64B, full, O_NONBLOCK) got n=%zd errno=%d\n",
			n, errno);
		goto out;
	}

	/* 10c: free 32B (<64B); atomic 64B write MUST return -1 / EAGAIN, not partial write */
	n = read(rfd, buf64, 32);
	if (n != 32) {
		fprintf(stderr, "  FAIL: 10c failed to read 32B (n=%zd)\n", n);
		goto out;
	}
	errno = 0;
	n = write(wfd, buf64, 64);
	if (n != -1 || errno != EAGAIN) {
		fprintf(stderr,
			"  FAIL: 10c write(64B with 32B free, O_NONBLOCK) expected -1/EAGAIN, got n=%zd errno=%d\n",
			n, errno);
		goto out;
	}

	/* Confirm those 32B are still free (atomic 64B write did not partially modify buffer) */
	n = write(wfd, buf64, 32);
	if (n != 32) {
		fprintf(stderr, "  FAIL: 10c expected 32B still free, write(32) returned %zd\n", n);
		goto out;
	}

	printf("[PASS] TC-10 (all O_NONBLOCK cases returned -1 with EAGAIN)\n");
	rc = 0;

out:
	free(fill);
	if (rfd >= 0)
		close(rfd);
	if (wfd >= 0)
		close(wfd);
	(void)drain_device(g_dev0);
	return rc;
}

/* -------------------------------------------------------------------------
 * TC-11: Signal (SIGUSR1 without SA_RESTART) interrupts sleeping read & write
 * ------------------------------------------------------------------------- */
static volatile sig_atomic_t g_sigusr1_hits = 0;

static void sigusr1_handler(int signo)
{
	(void)signo;
	g_sigusr1_hits++;
}

static int test_tc11_signal_eintr(void)
{
	struct sigaction sa, old_sa;
	int wfd = -1, rfd = -1;
	struct blocking_io_ctx ctx;
	pthread_t tid;
	uint8_t *fill = NULL;
	int rc = -1;

	printf("[RUN ] TC-11: SIGUSR1 (no SA_RESTART) interrupts sleeping read() and write()\n");

	if (drain_device(g_dev0) != 0)
		return -1;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = sigusr1_handler;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0; /* Explicitly NO SA_RESTART so -ERESTARTSYS surfaces as EINTR */
	g_sigusr1_hits = 0;

	if (sigaction(SIGUSR1, &sa, &old_sa) != 0) {
		fprintf(stderr, "  FAIL: sigaction(SIGUSR1) failed\n");
		return -1;
	}

	wfd = open(g_dev0, O_WRONLY);
	rfd = open(g_dev0, O_RDONLY);
	if (wfd < 0 || rfd < 0) {
		fprintf(stderr, "  FAIL: open failed\n");
		goto out;
	}

	/* 11a: Interrupt sleeping read() */
	memset(&ctx, 0, sizeof(ctx));
	ctx.fd = rfd;
	ctx.len = 32;
	atomic_init(&ctx.started, 0);
	atomic_init(&ctx.done, 0);

	if (pthread_create(&tid, NULL, blocking_reader_fn, &ctx) != 0) {
		fprintf(stderr, "  FAIL: pthread_create (read) failed\n");
		goto out;
	}
	while (!atomic_load(&ctx.started))
		sleep_ms(1);
	sleep_ms(150);

	for (int attempt = 0; attempt < 5 && !atomic_load(&ctx.done); attempt++) {
		pthread_kill(tid, SIGUSR1);
		sleep_ms(50);
	}
	pthread_join(tid, NULL);

	if (ctx.ret != -1 || ctx.err != EINTR) {
		fprintf(stderr, "  FAIL: 11a read() expected -1/EINTR, got ret=%zd err=%d\n",
			ctx.ret, ctx.err);
		goto out;
	}

	/* 11b: Interrupt sleeping write() on full buffer */
	fill = malloc(g_capacity);
	if (!fill)
		goto out;
	memset(fill, 0x55, g_capacity);
	if (write_all_blocking(wfd, fill, g_capacity) != (ssize_t)g_capacity) {
		fprintf(stderr, "  FAIL: 11b failed to fill buffer\n");
		goto out;
	}

	memset(&ctx, 0, sizeof(ctx));
	ctx.fd = wfd;
	memset(ctx.buf, 0xAA, 32);
	ctx.len = 32;
	atomic_init(&ctx.started, 0);
	atomic_init(&ctx.done, 0);

	if (pthread_create(&tid, NULL, blocking_writer_fn, &ctx) != 0) {
		fprintf(stderr, "  FAIL: pthread_create (write) failed\n");
		goto out;
	}
	while (!atomic_load(&ctx.started))
		sleep_ms(1);
	sleep_ms(150);

	for (int attempt = 0; attempt < 5 && !atomic_load(&ctx.done); attempt++) {
		pthread_kill(tid, SIGUSR1);
		sleep_ms(50);
	}
	pthread_join(tid, NULL);

	if (ctx.ret != -1 || ctx.err != EINTR) {
		fprintf(stderr, "  FAIL: 11b write() expected -1/EINTR, got ret=%zd err=%d\n",
			ctx.ret, ctx.err);
		goto out;
	}

	printf("[PASS] TC-11 (both read() and write() returned -1/EINTR; sig_hits=%d)\n",
	       (int)g_sigusr1_hits);
	rc = 0;

out:
	sigaction(SIGUSR1, &old_sa, NULL);
	free(fill);
	if (rfd >= 0)
		close(rfd);
	if (wfd >= 0)
		close(wfd);
	(void)drain_device(g_dev0);
	return rc;
}

/* -------------------------------------------------------------------------
 * TC-12: Invalid user pointers (NULL and PROT_NONE) -> EFAULT, buffer unchanged
 * ------------------------------------------------------------------------- */
static int test_tc12_efault_buffer_unchanged(void)
{
	int wfd = -1, rfd = -1;
	void *bad_ptr = MAP_FAILED;
	const char sentinel[] = "SENTINEL_EFAULT_CHECK_0123456789";
	char verify[64];
	ssize_t n;
	int rc = -1;

	printf("[RUN ] TC-12: Invalid pointers (NULL & PROT_NONE) -> EFAULT, buffer unchanged\n");

	if (drain_device(g_dev0) != 0)
		return -1;

	bad_ptr = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (bad_ptr == MAP_FAILED) {
		fprintf(stderr, "  FAIL: mmap(PROT_NONE) failed (errno=%d)\n", errno);
		return -1;
	}

	wfd = open(g_dev0, O_WRONLY);
	rfd = open(g_dev0, O_RDONLY | O_NONBLOCK);
	if (wfd < 0 || rfd < 0) {
		fprintf(stderr, "  FAIL: open failed\n");
		goto out;
	}

	/* Seed ring buffer with known sentinel data */
	if (write_all_blocking(wfd, (const uint8_t *)sentinel, sizeof(sentinel) - 1) !=
	    (ssize_t)(sizeof(sentinel) - 1)) {
		fprintf(stderr, "  FAIL: sentinel write failed\n");
		goto out;
	}

	/* 12a: read(NULL) -> EFAULT (volatile avoids compile-time -Wnonnull) */
	void *volatile null_ptr = NULL;

	errno = 0;
	n = read(rfd, null_ptr, 16);
	if (n != -1 || errno != EFAULT) {
		fprintf(stderr, "  FAIL: read(NULL) expected -1/EFAULT, got n=%zd errno=%d\n",
			n, errno);
		goto out;
	}

	/* 12b: read(PROT_NONE) -> EFAULT */
	errno = 0;
	n = read(rfd, bad_ptr, 16);
	if (n != -1 || errno != EFAULT) {
		fprintf(stderr, "  FAIL: read(PROT_NONE) expected -1/EFAULT, got n=%zd errno=%d\n",
			n, errno);
		goto out;
	}

	/* 12c: write(NULL) -> EFAULT */
	errno = 0;
	n = write(wfd, null_ptr, 16);
	if (n != -1 || errno != EFAULT) {
		fprintf(stderr, "  FAIL: write(NULL) expected -1/EFAULT, got n=%zd errno=%d\n",
			n, errno);
		goto out;
	}

	/* 12d: write(PROT_NONE) -> EFAULT */
	errno = 0;
	n = write(wfd, bad_ptr, 16);
	if (n != -1 || errno != EFAULT) {
		fprintf(stderr, "  FAIL: write(PROT_NONE) expected -1/EFAULT, got n=%zd errno=%d\n",
			n, errno);
		goto out;
	}

	/* Verify ring buffer content is completely unchanged */
	memset(verify, 0, sizeof(verify));
	n = read(rfd, verify, sizeof(verify));
	if (n != (ssize_t)(sizeof(sentinel) - 1) ||
	    memcmp(verify, sentinel, sizeof(sentinel) - 1) != 0) {
		fprintf(stderr, "  FAIL: buffer modified after EFAULT (n=%zd)\n", n);
		goto out;
	}

	errno = 0;
	n = read(rfd, verify, 16);
	if (n != -1 || errno != EAGAIN) {
		fprintf(stderr, "  FAIL: unexpected trailing bytes after EFAULT (n=%zd errno=%d)\n",
			n, errno);
		goto out;
	}

	printf("[PASS] TC-12 (all 4 invalid-pointer calls returned EFAULT; buffer intact)\n");
	rc = 0;

out:
	if (bad_ptr != MAP_FAILED)
		munmap(bad_ptr, 4096);
	if (rfd >= 0)
		close(rfd);
	if (wfd >= 0)
		close(wfd);
	(void)drain_device(g_dev0);
	return rc;
}

/* -------------------------------------------------------------------------
 * TC-13: poll() POLLIN / POLLOUT / POLLHUP across empty/data/full/EOF states
 * ------------------------------------------------------------------------- */
struct delayed_write_arg {
	int wfd;
	unsigned int delay_ms;
};

static void *delayed_write_fn(void *arg)
{
	struct delayed_write_arg *da = (struct delayed_write_arg *)arg;
	const char msg[] = "POLL_WAKEUP_DATA";

	sleep_ms(da->delay_ms);
	(void)write_all_blocking(da->wfd, (const uint8_t *)msg, sizeof(msg) - 1);
	return NULL;
}

static int test_tc13_poll(void)
{
	int wfd = -1, rfd = -1;
	struct pollfd pfd;
	uint8_t *fill = NULL;
	uint8_t *drainbuf = NULL;
	int rc = -1;

	printf("[RUN ] TC-13: poll() POLLIN / POLLOUT / POLLHUP state transitions\n");

	if (drain_device(g_dev0) != 0)
		return -1;

	fill = malloc(g_capacity);
	drainbuf = malloc(g_capacity);
	if (!fill || !drainbuf)
		goto out;
	memset(fill, 0x42, g_capacity);

	wfd = open(g_dev0, O_WRONLY);
	rfd = open(g_dev0, O_RDONLY);
	if (wfd < 0 || rfd < 0) {
		fprintf(stderr, "  FAIL: open failed\n");
		goto out;
	}

	/* State 1: Empty with writer open -> !POLLIN, !POLLHUP, POLLOUT */
	pfd.fd = rfd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	if (poll(&pfd, 1, 0) != 0 || (pfd.revents & (POLLIN | POLLHUP)) != 0) {
		fprintf(stderr, "  FAIL: State 1 (empty) reader revents=0x%x\n", pfd.revents);
		goto out;
	}
	pfd.fd = wfd;
	pfd.events = POLLOUT;
	pfd.revents = 0;
	if (poll(&pfd, 1, 0) != 1 || (pfd.revents & POLLOUT) == 0) {
		fprintf(stderr, "  FAIL: State 1 (empty) writer expected POLLOUT, revents=0x%x\n",
			pfd.revents);
		goto out;
	}

	/* State 2: Partially filled (64B) -> POLLIN and POLLOUT */
	if (write_all_blocking(wfd, fill, 64) != 64)
		goto out;
	pfd.fd = rfd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	if (poll(&pfd, 1, 0) != 1 || (pfd.revents & POLLIN) == 0) {
		fprintf(stderr, "  FAIL: State 2 (has data) reader expected POLLIN, revents=0x%x\n",
			pfd.revents);
		goto out;
	}
	pfd.fd = wfd;
	pfd.events = POLLOUT;
	pfd.revents = 0;
	if (poll(&pfd, 1, 0) != 1 || (pfd.revents & POLLOUT) == 0) {
		fprintf(stderr, "  FAIL: State 2 (not full) writer expected POLLOUT, revents=0x%x\n",
			pfd.revents);
		goto out;
	}

	/* State 3: Full -> POLLIN and !POLLOUT */
	if (write_all_blocking(wfd, fill, g_capacity - 64U) != (ssize_t)(g_capacity - 64U))
		goto out;
	pfd.fd = rfd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	if (poll(&pfd, 1, 0) != 1 || (pfd.revents & POLLIN) == 0) {
		fprintf(stderr, "  FAIL: State 3 (full) reader expected POLLIN, revents=0x%x\n",
			pfd.revents);
		goto out;
	}
	pfd.fd = wfd;
	pfd.events = POLLOUT;
	pfd.revents = 0;
	if (poll(&pfd, 1, 0) != 0 || (pfd.revents & POLLOUT) != 0) {
		fprintf(stderr, "  FAIL: State 3 (full) writer expected !POLLOUT, revents=0x%x\n",
			pfd.revents);
		goto out;
	}

	/* State 4: Blocking poll(POLLIN) wakes up when writer writes */
	if (read_exact_blocking(rfd, drainbuf, g_capacity) != (ssize_t)g_capacity)
		goto out;
	{
		pthread_t tid;
		struct delayed_write_arg da = { .wfd = wfd, .delay_ms = 100 };

		if (pthread_create(&tid, NULL, delayed_write_fn, &da) != 0)
			goto out;
		pfd.fd = rfd;
		pfd.events = POLLIN;
		pfd.revents = 0;
		int pret = poll(&pfd, 1, 2000);
		pthread_join(tid, NULL);

		if (pret != 1 || (pfd.revents & POLLIN) == 0) {
			fprintf(stderr, "  FAIL: State 4 blocking poll failed (pret=%d revents=0x%x)\n",
				pret, pfd.revents);
			goto out;
		}
		if (read_exact_blocking(rfd, drainbuf, 16) != 16)
			goto out;
	}

	/* State 5: Writer closed while empty -> POLLHUP */
	close(wfd);
	wfd = -1;
	pfd.fd = rfd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	if (poll(&pfd, 1, 200) <= 0 || (pfd.revents & POLLHUP) == 0) {
		fprintf(stderr, "  FAIL: State 5 (writer closed) expected POLLHUP, revents=0x%x\n",
			pfd.revents);
		goto out;
	}

	printf("[PASS] TC-13 (poll POLLIN/POLLOUT/blocking-wakeup/POLLHUP verified)\n");
	rc = 0;

out:
	free(fill);
	free(drainbuf);
	if (rfd >= 0)
		close(rfd);
	if (wfd >= 0)
		close(wfd);
	(void)drain_device(g_dev0);
	return rc;
}

/* -------------------------------------------------------------------------
 * TC-15: Multi-threaded stress test (default 4 writers + 4 readers, >= 60s)
 *        Self-verifying 64B packets: magic(4) + writer_id(4) + seq(8) + payload(44) + crc32(4)
 * ------------------------------------------------------------------------- */
struct __attribute__((packed)) sbpipe_packet {
	uint32_t magic;
	uint32_t writer_id;
	uint64_t seq;
	uint8_t payload[44];
	uint32_t crc32;
};

_Static_assert(sizeof(struct sbpipe_packet) == 64, "sbpipe_packet must be exactly 64 bytes");

struct writer_tracker {
	pthread_mutex_t lock;
	uint64_t *bits;
	uint64_t cap_bits;
	uint64_t total_received;
	uint64_t dup_count;
	uint64_t corrupt_seq_count;
	uint64_t oom_count;
};

static int tracker_init(struct writer_tracker *t)
{
	memset(t, 0, sizeof(*t));
	if (pthread_mutex_init(&t->lock, NULL) != 0)
		return -1;
	t->cap_bits = 65536ULL;
	t->bits = calloc((size_t)(t->cap_bits / 64ULL), sizeof(uint64_t));
	if (!t->bits) {
		pthread_mutex_destroy(&t->lock);
		return -1;
	}
	return 0;
}

static void tracker_destroy(struct writer_tracker *t)
{
	free(t->bits);
	pthread_mutex_destroy(&t->lock);
}

static void tracker_mark(struct writer_tracker *t, uint64_t seq)
{
	pthread_mutex_lock(&t->lock);

	if (seq >= MAX_TRACKED_SEQ) {
		t->corrupt_seq_count++;
		pthread_mutex_unlock(&t->lock);
		return;
	}

	if (seq >= t->cap_bits) {
		uint64_t new_cap = t->cap_bits;

		while (new_cap <= seq)
			new_cap *= 2ULL;

		uint64_t old_words = t->cap_bits / 64ULL;
		uint64_t new_words = new_cap / 64ULL;
		uint64_t *nb = realloc(t->bits, (size_t)new_words * sizeof(uint64_t));

		if (!nb) {
			t->oom_count++;
			pthread_mutex_unlock(&t->lock);
			return;
		}
		memset(nb + old_words, 0, (size_t)(new_words - old_words) * sizeof(uint64_t));
		t->bits = nb;
		t->cap_bits = new_cap;
	}

	uint64_t word = seq >> 6;
	uint64_t mask = 1ULL << (seq & 63ULL);

	if (t->bits[word] & mask) {
		t->dup_count++;
	} else {
		t->bits[word] |= mask;
		t->total_received++;
	}

	pthread_mutex_unlock(&t->lock);
}

struct stress_shared {
	uint32_t num_writers;
	uint32_t num_readers;
	uint64_t deadline_ms;
	pthread_barrier_t barrier;
	struct writer_tracker *trackers;
	uint64_t *sent_counts;
	atomic_uint_fast64_t write_errors;
	atomic_uint_fast64_t read_errors;
	atomic_uint_fast64_t short_reads;
	atomic_uint_fast64_t bad_magic;
	atomic_uint_fast64_t bad_writer_id;
	atomic_uint_fast64_t bad_crc;
};

struct stress_worker_arg {
	uint32_t id;
	struct stress_shared *sh;
};

static void fill_packet(struct sbpipe_packet *pkt, uint32_t wid, uint64_t seq)
{
	pkt->magic = SBPIPE_PKT_MAGIC;
	pkt->writer_id = wid;
	pkt->seq = seq;

	uint64_t state = ((uint64_t)wid << 32) ^ (seq * 0x9E3779B97F4A7C15ULL) ^ 0xA5A55A5AULL;
	for (size_t i = 0; i < sizeof(pkt->payload); i++) {
		state ^= state >> 12;
		state ^= state << 25;
		state ^= state >> 27;
		pkt->payload[i] = (uint8_t)((state * 0x2545F4914F6CDD1DULL) >> 56);
	}
	pkt->crc32 = crc32_calc(pkt, offsetof(struct sbpipe_packet, crc32));
}

static void *stress_writer_fn(void *arg)
{
	struct stress_worker_arg *wa = (struct stress_worker_arg *)arg;
	struct stress_shared *sh = wa->sh;
	struct sbpipe_packet pkt;
	uint64_t seq = 0;
	int fd = open(g_dev0, O_WRONLY);

	pthread_barrier_wait(&sh->barrier);

	if (fd < 0) {
		atomic_fetch_add(&sh->write_errors, 1);
		return NULL;
	}

	for (;;) {
		if (seq >= 1000ULL && (seq & 0x3FFULL) == 0ULL) {
			if (monotonic_ms() >= sh->deadline_ms)
				break;
		}

		fill_packet(&pkt, wa->id, seq);

		ssize_t n;
		do {
			n = write(fd, &pkt, sizeof(pkt));
		} while (n < 0 && errno == EINTR);

		if (n != (ssize_t)sizeof(pkt)) {
			atomic_fetch_add(&sh->write_errors, 1);
			break;
		}
		seq++;
	}

	sh->sent_counts[wa->id] = seq;
	close(fd);
	return NULL;
}

static void *stress_reader_fn(void *arg)
{
	struct stress_worker_arg *ra = (struct stress_worker_arg *)arg;
	struct stress_shared *sh = ra->sh;
	struct sbpipe_packet pkt;
	int fd = open(g_dev0, O_RDONLY);

	pthread_barrier_wait(&sh->barrier);

	if (fd < 0) {
		atomic_fetch_add(&sh->read_errors, 1);
		return NULL;
	}

	for (;;) {
		ssize_t n = read(fd, &pkt, sizeof(pkt));

		if (n == 0)
			break;
		if (n < 0) {
			if (errno == EINTR)
				continue;
			atomic_fetch_add(&sh->read_errors, 1);
			break;
		}
		if (n != (ssize_t)sizeof(pkt)) {
			atomic_fetch_add(&sh->short_reads, 1);
			continue;
		}
		if (pkt.magic != SBPIPE_PKT_MAGIC) {
			atomic_fetch_add(&sh->bad_magic, 1);
			continue;
		}
		if (pkt.writer_id >= sh->num_writers) {
			atomic_fetch_add(&sh->bad_writer_id, 1);
			continue;
		}
		uint32_t expect_crc = crc32_calc(&pkt, offsetof(struct sbpipe_packet, crc32));
		if (pkt.crc32 != expect_crc) {
			atomic_fetch_add(&sh->bad_crc, 1);
			continue;
		}

		tracker_mark(&sh->trackers[pkt.writer_id], pkt.seq);
	}

	close(fd);
	return NULL;
}

static int test_tc15_stress(void)
{
	struct stress_shared sh;
	pthread_t *wtids = NULL, *rtids = NULL;
	struct stress_worker_arg *wargs = NULL, *rargs = NULL;
	uint32_t W = (uint32_t)g_stress_writers;
	uint32_t R = (uint32_t)g_stress_readers;
	int rc = -1;

	printf("[RUN ] TC-15: Stress test (%u writers + %u readers, duration=%ds, 64B CRC32 packets)\n",
	       W, R, g_stress_duration);

	if (W == 0 || R == 0 || g_stress_duration <= 0) {
		fprintf(stderr, "  FAIL: invalid stress parameters\n");
		return -1;
	}

	crc32_init();

	if (drain_device(g_dev0) != 0) {
		fprintf(stderr, "  FAIL: drain_device failed\n");
		return -1;
	}

	memset(&sh, 0, sizeof(sh));
	sh.num_writers = W;
	sh.num_readers = R;
	atomic_init(&sh.write_errors, 0);
	atomic_init(&sh.read_errors, 0);
	atomic_init(&sh.short_reads, 0);
	atomic_init(&sh.bad_magic, 0);
	atomic_init(&sh.bad_writer_id, 0);
	atomic_init(&sh.bad_crc, 0);

	sh.trackers = calloc(W, sizeof(*sh.trackers));
	sh.sent_counts = calloc(W, sizeof(*sh.sent_counts));
	wtids = calloc(W, sizeof(*wtids));
	rtids = calloc(R, sizeof(*rtids));
	wargs = calloc(W, sizeof(*wargs));
	rargs = calloc(R, sizeof(*rargs));

	if (!sh.trackers || !sh.sent_counts || !wtids || !rtids || !wargs || !rargs) {
		fprintf(stderr, "  FAIL: allocation failed\n");
		goto cleanup_alloc;
	}

	uint32_t inited_trackers = 0;
	for (uint32_t i = 0; i < W; i++) {
		if (tracker_init(&sh.trackers[i]) != 0) {
			fprintf(stderr, "  FAIL: tracker_init failed\n");
			goto cleanup_trackers;
		}
		inited_trackers++;
	}

	if (pthread_barrier_init(&sh.barrier, NULL, W + R) != 0) {
		fprintf(stderr, "  FAIL: pthread_barrier_init failed\n");
		goto cleanup_trackers;
	}

	uint64_t t_start = monotonic_ms();
	sh.deadline_ms = t_start + (uint64_t)g_stress_duration * 1000ULL;

	for (uint32_t i = 0; i < R; i++) {
		rargs[i].id = i;
		rargs[i].sh = &sh;
		if (pthread_create(&rtids[i], NULL, stress_reader_fn, &rargs[i]) != 0) {
			fprintf(stderr, "  FAIL: reader thread %u create failed\n", i);
			return -1;
		}
	}
	for (uint32_t i = 0; i < W; i++) {
		wargs[i].id = i;
		wargs[i].sh = &sh;
		if (pthread_create(&wtids[i], NULL, stress_writer_fn, &wargs[i]) != 0) {
			fprintf(stderr, "  FAIL: writer thread %u create failed\n", i);
			return -1;
		}
	}

	for (uint32_t i = 0; i < W; i++)
		pthread_join(wtids[i], NULL);
	for (uint32_t i = 0; i < R; i++)
		pthread_join(rtids[i], NULL);

	uint64_t elapsed_ms = monotonic_ms() - t_start;
	pthread_barrier_destroy(&sh.barrier);

	/* Verify every single (writer_id, seq) was received exactly once */
	uint64_t total_sent = 0;
	uint64_t total_recv = 0;
	uint64_t total_dups = 0;
	uint64_t total_missing = 0;
	uint64_t total_corrupt_seq = 0;
	uint64_t total_oom = 0;

	for (uint32_t w = 0; w < W; w++) {
		uint64_t sent = sh.sent_counts[w];
		struct writer_tracker *t = &sh.trackers[w];

		total_sent += sent;
		total_recv += t->total_received;
		total_dups += t->dup_count;
		total_corrupt_seq += t->corrupt_seq_count;
		total_oom += t->oom_count;

		for (uint64_t s = 0; s < sent; s++) {
			if (s >= t->cap_bits || !(t->bits[s >> 6] & (1ULL << (s & 63ULL))))
				total_missing++;
		}
	}

	uint64_t werr = atomic_load(&sh.write_errors);
	uint64_t rerr = atomic_load(&sh.read_errors);
	uint64_t sreads = atomic_load(&sh.short_reads);
	uint64_t bmagic = atomic_load(&sh.bad_magic);
	uint64_t bwid = atomic_load(&sh.bad_writer_id);
	uint64_t bcrc = atomic_load(&sh.bad_crc);

	double mb = (double)(total_sent * sizeof(struct sbpipe_packet)) / (1024.0 * 1024.0);
	double secs = elapsed_ms > 0 ? (double)elapsed_ms / 1000.0 : 0.001;

	printf("  Stats: elapsed=%.2fs, sent=%" PRIu64 " pkts (%.2f MB, %.2f MB/s), recv=%" PRIu64 " pkts\n",
	       secs, total_sent, mb, mb / secs, total_recv);
	printf("  Errors: write=%" PRIu64 " read=%" PRIu64 " short=%" PRIu64
	       " magic=%" PRIu64 " wid=%" PRIu64 " crc=%" PRIu64
	       " dup=%" PRIu64 " missing=%" PRIu64 " corrupt_seq=%" PRIu64 " oom=%" PRIu64 "\n",
	       werr, rerr, sreads, bmagic, bwid, bcrc,
	       total_dups, total_missing, total_corrupt_seq, total_oom);

	if (total_sent == 0 || werr != 0 || rerr != 0 || sreads != 0 ||
	    bmagic != 0 || bwid != 0 || bcrc != 0 || total_dups != 0 ||
	    total_missing != 0 || total_corrupt_seq != 0 || total_oom != 0 ||
	    total_recv != total_sent) {
		fprintf(stderr, "  FAIL: TC-15 integrity verification failed\n");
		rc = -1;
	} else {
		printf("[PASS] TC-15 (0 lost, 0 duplicate, 0 corrupted across %" PRIu64 " packets)\n",
		       total_recv);
		rc = 0;
	}

cleanup_trackers:
	for (uint32_t i = 0; i < inited_trackers; i++)
		tracker_destroy(&sh.trackers[i]);
cleanup_alloc:
	free(sh.trackers);
	free(sh.sent_counts);
	free(wtids);
	free(rtids);
	free(wargs);
	free(rargs);
	(void)drain_device(g_dev0);
	return rc;
}

/* -------------------------------------------------------------------------
 * Test registry & CLI
 * ------------------------------------------------------------------------- */
struct test_entry {
	const char *id;
	int (*fn)(void);
};

static const struct test_entry g_tests[] = {
	{ "TC-01", test_tc01_devices_independent },
	{ "TC-02", test_tc02_capacity },
	{ "TC-03", test_tc03_lseek_espipe },
	{ "TC-04", test_tc04_read_fifo_partial },
	{ "TC-05", test_tc05_read_blocks_and_wakes },
	{ "TC-06", test_tc06_read_eof },
	{ "TC-07", test_tc07_write_partial },
	{ "TC-08", test_tc08_write_blocks_and_wakes },
	{ "TC-09", test_tc09_atomic_write_64b },
	{ "TC-10", test_tc10_nonblock },
	{ "TC-11", test_tc11_signal_eintr },
	{ "TC-12", test_tc12_efault_buffer_unchanged },
	{ "TC-13", test_tc13_poll },
	{ "TC-15", test_tc15_stress },
};

static void print_usage(const char *prog)
{
	printf("Usage: %s [options]\n"
	       "Options:\n"
	       "  --test TC-XX     Run a single test (TC-01..TC-13, TC-15)\n"
	       "  --all            Run all C test cases (default)\n"
	       "  --capacity N     Expected ring buffer capacity in bytes (default: 4096)\n"
	       "  --duration N     Stress test (TC-15) duration in seconds (default: 60)\n"
	       "  --writers W      Stress test writer threads (default: 4)\n"
	       "  --readers R      Stress test reader threads (default: 4)\n"
	       "  --dev0 PATH      Device 0 path (default: /dev/sbpipe0)\n"
	       "  --dev1 PATH      Device 1 path (default: /dev/sbpipe1)\n"
	       "  --help           Show this help\n",
	       prog);
}

int main(int argc, char **argv)
{
	const char *single_test = NULL;
	size_t ntests = sizeof(g_tests) / sizeof(g_tests[0]);
	int passed = 0, failed = 0;

	/* Line-buffer stdout so logs stay ordered when redirected */
	setvbuf(stdout, NULL, _IOLBF, 0);

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--test") == 0 && i + 1 < argc) {
			single_test = argv[++i];
		} else if (strcmp(argv[i], "--all") == 0) {
			single_test = NULL;
		} else if (strcmp(argv[i], "--capacity") == 0 && i + 1 < argc) {
			g_capacity = (size_t)strtoull(argv[++i], NULL, 10);
		} else if (strcmp(argv[i], "--duration") == 0 && i + 1 < argc) {
			g_stress_duration = atoi(argv[++i]);
		} else if (strcmp(argv[i], "--writers") == 0 && i + 1 < argc) {
			g_stress_writers = atoi(argv[++i]);
		} else if (strcmp(argv[i], "--readers") == 0 && i + 1 < argc) {
			g_stress_readers = atoi(argv[++i]);
		} else if (strcmp(argv[i], "--dev0") == 0 && i + 1 < argc) {
			g_dev0 = argv[++i];
		} else if (strcmp(argv[i], "--dev1") == 0 && i + 1 < argc) {
			g_dev1 = argv[++i];
		} else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
			print_usage(argv[0]);
			return 0;
		} else {
			fprintf(stderr, "Unknown option: %s\n", argv[i]);
			print_usage(argv[0]);
			return 2;
		}
	}

	if (single_test) {
		for (size_t i = 0; i < ntests; i++) {
			if (strcmp(g_tests[i].id, single_test) == 0) {
				int r = g_tests[i].fn();
				return r == 0 ? 0 : 1;
			}
		}
		fprintf(stderr, "Unknown test ID: %s\n", single_test);
		return 2;
	}

	for (size_t i = 0; i < ntests; i++) {
		if (g_tests[i].fn() == 0)
			passed++;
		else
			failed++;
	}

	printf("\n=== C Test Suite Summary: %d passed, %d failed ===\n", passed, failed);
	return failed == 0 ? 0 : 1;
}
