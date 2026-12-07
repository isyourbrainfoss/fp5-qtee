#include "fp5_quiesce.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int fails;

#define CHECK(c, msg) do { if (!(c)) { printf("FAIL %s\n", msg); fails++; } } while (0)

static long mono_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (long)t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}

struct hold {
	struct fp5_quiesce *q;
	volatile int entered;
	volatile int release;
	volatile int queued;
	volatile int rc;
	volatile int ran;
};

static void *hold_invoke(void *arg)
{
	struct hold *h = arg;

	{
		int queued = 0;

		h->rc = fp5_quiesce_enter_invoke(h->q, &queued);
		h->queued = queued;
	}
	h->entered = 1;
	if (h->rc == 0) {
		while (!h->release)
			usleep(1000);
		fp5_quiesce_leave_invoke(h->q);
	}
	h->ran = 1;
	return NULL;
}

static void *hold_listen(void *arg)
{
	struct hold *h = arg;

	fp5_quiesce_enter_listen(h->q, NULL);
	h->entered = 1;
	while (!h->release)
		usleep(1000);
	fp5_quiesce_leave_listen(h->q);
	h->ran = 1;
	return NULL;
}

struct drain_job {
	struct fp5_quiesce *q;
	unsigned ms;
	struct fp5_qz_report *rep;
};

static void *run_drain(void *arg)
{
	struct drain_job *j = arg;

	fp5_quiesce_drain(j->q, j->ms, j->rep);
	return NULL;
}

static void test_open_gate_does_not_wait(void)
{
	struct fp5_quiesce *q = fp5_quiesce_create();
	struct fp5_qz_report r;
	int queued = 1;
	long t0 = mono_ms();

	CHECK(fp5_quiesce_enter_invoke(q, &queued) == 0, "enter");
	CHECK(!queued, "did not queue");
	CHECK(mono_ms() - t0 < 50, "enter was immediate");
	CHECK(fp5_quiesce_inflight_invoke(q) == 1, "counted");
	fp5_quiesce_leave_invoke(q);
	CHECK(fp5_quiesce_inflight_invoke(q) == 0, "cleared");
	fp5_quiesce_drain(q, 50, &r);
	CHECK(!r.timed_out && !r.aborted, "empty drain");
	CHECK(r.waited_ms < 50, "empty drain did not wait");
	CHECK(fp5_quiesce_closed(q), "drain closes the gate");
	fp5_quiesce_destroy(q);
}

static void test_drain_waits_for_invoke(void)
{
	struct hold h;
	struct fp5_qz_report r;
	struct drain_job job;
	pthread_t t, d;

	memset(&h, 0, sizeof(h));
	memset(&r, 0, sizeof(r));
	h.q = fp5_quiesce_create();
	CHECK(pthread_create(&t, NULL, hold_invoke, &h) == 0, "holder");
	while (!h.entered)
		usleep(1000);
	job.q = h.q;
	job.ms = 1000;
	job.rep = &r;
	CHECK(pthread_create(&d, NULL, run_drain, &job) == 0, "drain");
	while (!fp5_quiesce_closed(h.q))
		usleep(1000);
	usleep(80 * 1000);
	h.release = 1;
	pthread_join(d, NULL);
	CHECK(!r.timed_out, "finished inside the bound");
	CHECK(r.waited_ms >= 40 && r.waited_ms < 800, "waited for the invoke");
	CHECK(r.invoke_at_start == 1, "saw the invoke");
	CHECK(r.still_invoke == 0, "invoke finished");
	pthread_join(t, NULL);
	fp5_quiesce_destroy(h.q);
}

static void test_drain_times_out(void)
{
	struct hold h;
	struct fp5_qz_report r;
	pthread_t t;
	long t0;

	memset(&h, 0, sizeof(h));
	h.q = fp5_quiesce_create();
	CHECK(pthread_create(&t, NULL, hold_invoke, &h) == 0, "holder");
	while (!h.entered)
		usleep(1000);
	t0 = mono_ms();
	fp5_quiesce_drain(h.q, 120, &r);
	CHECK(r.timed_out, "timed out");
	CHECK(r.still_invoke == 1, "invoke still running");
	CHECK(r.waited_ms >= 80 && r.waited_ms < 800, "bounded wait");
	CHECK(mono_ms() - t0 < 800, "did not wait out the holder");
	CHECK(fp5_quiesce_closed(h.q), "gate stays closed");
	h.release = 1;
	pthread_join(t, NULL);
	fp5_quiesce_destroy(h.q);
}

static void test_queued_runs_on_resume(void)
{
	struct hold h;
	struct fp5_qz_report r;
	pthread_t t;
	unsigned n;

	memset(&h, 0, sizeof(h));
	h.q = fp5_quiesce_create();
	fp5_quiesce_drain(h.q, 0, &r);
	CHECK(fp5_quiesce_closed(h.q), "closed");
	CHECK(pthread_create(&t, NULL, hold_invoke, &h) == 0, "waiter");
	while (fp5_quiesce_waiters(h.q) == 0)
		usleep(1000);
	CHECK(!h.ran, "still queued");
	n = fp5_quiesce_resume(h.q);
	CHECK(n == 1, "one waiter");
	while (!h.entered)
		usleep(1000);
	CHECK(h.queued == 1, "reports that it waited");
	h.release = 1;
	pthread_join(t, NULL);
	CHECK(h.ran && h.rc == 0, "ran");
	CHECK(!fp5_quiesce_closed(h.q), "gate open");
	CHECK(fp5_quiesce_inflight_invoke(h.q) == 0, "left the invoke");
	fp5_quiesce_destroy(h.q);
}

static void test_listen_during_quiesce_is_not_blocked(void)
{
	struct fp5_quiesce *q = fp5_quiesce_create();
	struct fp5_qz_report r;
	int during = 0;
	long t0;

	fp5_quiesce_drain(q, 0, &r);
	t0 = mono_ms();
	fp5_quiesce_enter_listen(q, &during);
	CHECK(mono_ms() - t0 < 50, "listen did not wait");
	CHECK(during == 1, "marked during quiesce");
	CHECK(fp5_quiesce_listen_during(q) == 1, "counted");
	CHECK(fp5_quiesce_inflight_listen(q) == 1, "in flight");
	fp5_quiesce_leave_listen(q);
	CHECK(fp5_quiesce_inflight_listen(q) == 0, "listen done");
	/* The count stays until resume, so the log can report it. */
	CHECK(fp5_quiesce_listen_during(q) == 1, "count kept");
	CHECK(fp5_quiesce_resume(q) == 0, "no queued command");
	CHECK(fp5_quiesce_listen_during(q) == 0, "count cleared on resume");
	fp5_quiesce_destroy(q);
}

static void test_drain_waits_for_listen(void)
{
	struct hold h;
	struct fp5_qz_report r;
	struct drain_job job;
	pthread_t t, d;

	memset(&h, 0, sizeof(h));
	memset(&r, 0, sizeof(r));
	h.q = fp5_quiesce_create();
	CHECK(pthread_create(&t, NULL, hold_listen, &h) == 0, "listener");
	while (!h.entered)
		usleep(1000);
	job.q = h.q;
	job.ms = 1000;
	job.rep = &r;
	CHECK(pthread_create(&d, NULL, run_drain, &job) == 0, "drain");
	while (!fp5_quiesce_closed(h.q))
		usleep(1000);
	usleep(80 * 1000);
	h.release = 1;
	pthread_join(d, NULL);
	CHECK(!r.timed_out, "listen finished in time");
	CHECK(r.listen_at_start == 1, "saw the listener");
	CHECK(r.waited_ms >= 40 && r.waited_ms < 800, "waited for the listener");
	pthread_join(t, NULL);
	fp5_quiesce_destroy(h.q);
}

static void test_shutdown_unblocks(void)
{
	struct hold h;
	struct fp5_qz_report r;
	pthread_t t;

	memset(&h, 0, sizeof(h));
	h.q = fp5_quiesce_create();
	fp5_quiesce_drain(h.q, 0, &r);
	CHECK(pthread_create(&t, NULL, hold_invoke, &h) == 0, "waiter");
	while (fp5_quiesce_waiters(h.q) == 0)
		usleep(1000);
	fp5_quiesce_shutdown(h.q);
	pthread_join(t, NULL);
	CHECK(h.rc == -1, "shutdown does not count the command");
	CHECK(h.ran, "waiter returned");
	fp5_quiesce_destroy(h.q);
}

static void test_fsync_noted_file(void)
{
	struct fp5_quiesce *q = fp5_quiesce_create();
	struct fp5_qz_report r;
	char dir[] = "/tmp/fp5-qz-XXXXXX";
	char path[256];
	int fd;

	CHECK(mkdtemp(dir) != NULL, "temp dir");
	snprintf(path, sizeof(path), "%s/note", dir);
	fd = open(path, O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
	CHECK(fd >= 0, "create");
	CHECK(write(fd, "xyz", 3) == 3, "write");
	close(fd);
	fp5_quiesce_note_gp(q, path);
	memset(&r, 0, sizeof(r));
	fp5_quiesce_fsync_gp(q, &r);
	CHECK(r.gp_fsynced == 1, "fsynced the file");
	CHECK(r.gp_errors == 0, "no fsync error");
	unlink(path);
	/* Gone: parent directory fsync still counts as success. */
	fp5_quiesce_note_gp(q, path);
	fp5_quiesce_fsync_gp(q, &r);
	CHECK(r.gp_errors == 0, "unlinked path fsyncs the directory");
	rmdir(dir);
	fp5_quiesce_destroy(q);
}

static void test_timeout_env(void)
{
	const char *old = getenv("FP5_QTEE_QUIESCE_MS");
	char saved[64];

	if (old)
		snprintf(saved, sizeof(saved), "%s", old);
	unsetenv("FP5_QTEE_QUIESCE_MS");
	CHECK(fp5_quiesce_timeout_ms() == FP5_QZ_TIMEOUT_DEFAULT_MS, "default");
	setenv("FP5_QTEE_QUIESCE_MS", "50", 1);
	CHECK(fp5_quiesce_timeout_ms() == 50, "override");
	setenv("FP5_QTEE_QUIESCE_MS", "0", 1);
	CHECK(fp5_quiesce_timeout_ms() == 0, "zero kept");
	setenv("FP5_QTEE_QUIESCE_MS", "999999", 1);
	CHECK(fp5_quiesce_timeout_ms() == FP5_QZ_TIMEOUT_MAX_MS, "capped");
	setenv("FP5_QTEE_QUIESCE_MS", "nope", 1);
	CHECK(fp5_quiesce_timeout_ms() == FP5_QZ_TIMEOUT_DEFAULT_MS, "junk");
	setenv("FP5_QTEE_QUIESCE_MS", "", 1);
	CHECK(fp5_quiesce_timeout_ms() == FP5_QZ_TIMEOUT_DEFAULT_MS, "empty");
	if (old)
		setenv("FP5_QTEE_QUIESCE_MS", saved, 1);
	else
		unsetenv("FP5_QTEE_QUIESCE_MS");
}

int main(void)
{
	test_open_gate_does_not_wait();
	test_drain_waits_for_invoke();
	test_drain_times_out();
	test_queued_runs_on_resume();
	test_listen_during_quiesce_is_not_blocked();
	test_drain_waits_for_listen();
	test_shutdown_unblocks();
	test_fsync_noted_file();
	test_timeout_env();
	if (fails) {
		printf("%d failed\n", fails);
		return 1;
	}
	printf("ok\n");
	return 0;
}
