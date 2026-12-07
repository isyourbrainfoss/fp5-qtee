#include "fp5_quiesce.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define FP5_QZ_GP_MAX 32
#define FP5_QZ_GP_PATH 320

struct fp5_quiesce {
	pthread_mutex_t mu;
	pthread_cond_t cv;
	int closed;
	int stop;
	unsigned inflight_invoke;
	unsigned inflight_listen;
	unsigned listen_during;
	unsigned waiters;
	char gp[FP5_QZ_GP_MAX][FP5_QZ_GP_PATH];
	unsigned gp_n;
	int gp_trunc;
};

static void mono(struct timespec *ts)
{
	clock_gettime(CLOCK_MONOTONIC, ts);
}

static long since_ms(const struct timespec *t0)
{
	struct timespec n;
	long ms;

	mono(&n);
	ms = (long)(n.tv_sec - t0->tv_sec) * 1000L;
	ms += (long)(n.tv_nsec - t0->tv_nsec) / 1000000L;
	if (ms < 0)
		ms = 0;
	return ms;
}

static void add_ms(struct timespec *ts, unsigned ms)
{
	ts->tv_sec += ms / 1000u;
	ts->tv_nsec += (long)(ms % 1000u) * 1000000L;
	if (ts->tv_nsec >= 1000000000L) {
		ts->tv_sec++;
		ts->tv_nsec -= 1000000000L;
	}
}

struct fp5_quiesce *fp5_quiesce_create(void)
{
	struct fp5_quiesce *q;
	pthread_condattr_t ca;

	q = calloc(1, sizeof(*q));
	if (!q)
		return NULL;
	pthread_mutex_init(&q->mu, NULL);
	pthread_condattr_init(&ca);
	pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
	pthread_cond_init(&q->cv, &ca);
	pthread_condattr_destroy(&ca);
	return q;
}

void fp5_quiesce_shutdown(struct fp5_quiesce *q)
{
	if (!q)
		return;
	pthread_mutex_lock(&q->mu);
	q->stop = 1;
	q->closed = 0;
	pthread_cond_broadcast(&q->cv);
	pthread_mutex_unlock(&q->mu);
}

void fp5_quiesce_destroy(struct fp5_quiesce *q)
{
	if (!q)
		return;
	fp5_quiesce_shutdown(q);
	pthread_cond_destroy(&q->cv);
	pthread_mutex_destroy(&q->mu);
	free(q);
}

unsigned fp5_quiesce_timeout_ms(void)
{
	const char *e = getenv("FP5_QTEE_QUIESCE_MS");
	char *end;
	unsigned long v;

	if (!e || !*e)
		return FP5_QZ_TIMEOUT_DEFAULT_MS;
	errno = 0;
	v = strtoul(e, &end, 10);
	if (end == e || *end || errno == ERANGE)
		return FP5_QZ_TIMEOUT_DEFAULT_MS;
	if (v > FP5_QZ_TIMEOUT_MAX_MS)
		return FP5_QZ_TIMEOUT_MAX_MS;
	return (unsigned)v;
}

int fp5_quiesce_enter_invoke(struct fp5_quiesce *q, int *queued)
{
	int waited = 0;

	if (queued)
		*queued = 0;
	if (!q)
		return 0;
	pthread_mutex_lock(&q->mu);
	if (q->closed && !q->stop) {
		q->waiters++;
		waited = 1;
		while (q->closed && !q->stop)
			pthread_cond_wait(&q->cv, &q->mu);
		q->waiters--;
	}
	if (q->stop) {
		pthread_mutex_unlock(&q->mu);
		return -1;
	}
	q->inflight_invoke++;
	pthread_mutex_unlock(&q->mu);
	if (queued)
		*queued = waited;
	return 0;
}

void fp5_quiesce_leave_invoke(struct fp5_quiesce *q)
{
	if (!q)
		return;
	pthread_mutex_lock(&q->mu);
	if (q->inflight_invoke)
		q->inflight_invoke--;
	if (!q->inflight_invoke && !q->inflight_listen)
		pthread_cond_broadcast(&q->cv);
	pthread_mutex_unlock(&q->mu);
}

void fp5_quiesce_enter_listen(struct fp5_quiesce *q, int *during)
{
	int d = 0;

	if (!q) {
		if (during)
			*during = 0;
		return;
	}
	pthread_mutex_lock(&q->mu);
	q->inflight_listen++;
	if (q->closed) {
		q->listen_during++;
		d = 1;
	}
	pthread_mutex_unlock(&q->mu);
	if (during)
		*during = d;
}

void fp5_quiesce_leave_listen(struct fp5_quiesce *q)
{
	if (!q)
		return;
	pthread_mutex_lock(&q->mu);
	if (q->inflight_listen)
		q->inflight_listen--;
	if (!q->inflight_invoke && !q->inflight_listen)
		pthread_cond_broadcast(&q->cv);
	pthread_mutex_unlock(&q->mu);
}

void fp5_quiesce_drain(struct fp5_quiesce *q, unsigned timeout_ms,
		       struct fp5_qz_report *out)
{
	struct fp5_qz_report r;
	struct timespec t0, deadline;

	memset(&r, 0, sizeof(r));
	if (!q) {
		if (out)
			*out = r;
		return;
	}
	mono(&t0);
	deadline = t0;
	add_ms(&deadline, timeout_ms);
	pthread_mutex_lock(&q->mu);
	q->closed = 1;
	r.invoke_at_start = q->inflight_invoke;
	r.listen_at_start = q->inflight_listen;
	while (!q->stop && (q->inflight_invoke || q->inflight_listen)) {
		if (pthread_cond_timedwait(&q->cv, &q->mu, &deadline) == ETIMEDOUT)
			break;
	}
	r.aborted = q->stop;
	r.still_invoke = q->inflight_invoke;
	r.still_listen = q->inflight_listen;
	r.timed_out = !q->stop && (q->inflight_invoke || q->inflight_listen);
	r.listen_during = q->listen_during;
	r.waiters = q->waiters;
	pthread_mutex_unlock(&q->mu);
	r.waited_ms = since_ms(&t0);
	if (out)
		*out = r;
}

void fp5_quiesce_note_gp(struct fp5_quiesce *q, const char *path)
{
	size_t n;

	if (!q || !path || !path[0])
		return;
	n = strlen(path);
	pthread_mutex_lock(&q->mu);
	if (n >= FP5_QZ_GP_PATH || q->gp_n >= FP5_QZ_GP_MAX)
		q->gp_trunc = 1;
	else {
		memcpy(q->gp[q->gp_n], path, n + 1);
		q->gp_n++;
	}
	pthread_mutex_unlock(&q->mu);
}

static int fsync_fd(int fd)
{
	int rc;

	if (fd < 0)
		return -1;
	rc = fsync(fd);
	close(fd);
	return rc;
}

static int fsync_parent(const char *path)
{
	char dir[FP5_QZ_GP_PATH];
	char *slash;
	int fd;

	if (strlen(path) >= sizeof(dir))
		return -1;
	memcpy(dir, path, strlen(path) + 1);
	slash = strrchr(dir, '/');
	if (!slash || slash == dir)
		return 0;
	*slash = '\0';
	fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	return fsync_fd(fd);
}

static int fsync_one(const char *path)
{
	struct stat st;
	int fd = -1, exists = 0, file_ok = 0, is_dir = 0;

	if (!stat(path, &st)) {
		exists = 1;
		is_dir = S_ISDIR(st.st_mode);
		if (is_dir)
			fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
		else
			fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
		if (fsync_fd(fd) == 0)
			file_ok = 1;
	}
	/* A file that is still there must hit disk. A directory fsync
	 * covers its own entries. An unlink only needs the parent. */
	if (exists && !file_ok)
		return -1;
	if (is_dir)
		return 0;
	return fsync_parent(path);
}

void fp5_quiesce_fsync_gp(struct fp5_quiesce *q, struct fp5_qz_report *out)
{
	char paths[FP5_QZ_GP_MAX][FP5_QZ_GP_PATH];
	unsigned n, i, ok = 0, err = 0;
	int trunc;

	if (!q)
		return;
	pthread_mutex_lock(&q->mu);
	n = q->gp_n;
	trunc = q->gp_trunc;
	if (n)
		memcpy(paths, q->gp, n * FP5_QZ_GP_PATH);
	q->gp_n = 0;
	q->gp_trunc = 0;
	pthread_mutex_unlock(&q->mu);
	for (i = 0; i < n; i++) {
		if (fsync_one(paths[i]) == 0)
			ok++;
		else
			err++;
	}
	if (trunc) {
		int fd = open("/mnt/persist", O_RDONLY | O_DIRECTORY | O_CLOEXEC);

		if (fsync_fd(fd) == 0)
			ok++;
		else
			err++;
	}
	if (out) {
		out->gp_fsynced = ok;
		out->gp_errors = err;
	}
}

unsigned fp5_quiesce_resume(struct fp5_quiesce *q)
{
	unsigned n = 0;

	if (!q)
		return 0;
	pthread_mutex_lock(&q->mu);
	n = q->waiters;
	q->closed = 0;
	q->listen_during = 0;
	pthread_cond_broadcast(&q->cv);
	pthread_mutex_unlock(&q->mu);
	return n;
}

int fp5_quiesce_closed(struct fp5_quiesce *q)
{
	int c;

	if (!q)
		return 0;
	pthread_mutex_lock(&q->mu);
	c = q->closed;
	pthread_mutex_unlock(&q->mu);
	return c;
}

static unsigned field_get(struct fp5_quiesce *q, int which)
{
	unsigned n = 0;

	if (!q)
		return 0;
	pthread_mutex_lock(&q->mu);
	if (which == 0)
		n = q->waiters;
	else if (which == 1)
		n = q->inflight_invoke;
	else if (which == 2)
		n = q->inflight_listen;
	else
		n = q->listen_during;
	pthread_mutex_unlock(&q->mu);
	return n;
}

unsigned fp5_quiesce_waiters(struct fp5_quiesce *q)
{
	return field_get(q, 0);
}

unsigned fp5_quiesce_inflight_invoke(struct fp5_quiesce *q)
{
	return field_get(q, 1);
}

unsigned fp5_quiesce_inflight_listen(struct fp5_quiesce *q)
{
	return field_get(q, 2);
}

unsigned fp5_quiesce_listen_during(struct fp5_quiesce *q)
{
	return field_get(q, 3);
}
